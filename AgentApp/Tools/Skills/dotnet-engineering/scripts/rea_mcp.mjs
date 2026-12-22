// Embedded by both hosts, with no standalone command or tool-name interface.
// The parent supplies its verified package, fixed operations and isolated Node
// permissions. A private pipe carries one synchronous operation at a time.
import { join } from 'node:path';
import { createInterface } from 'node:readline';
import { pathToFileURL } from 'node:url';
import { isDeepStrictEqual as same } from 'node:util';
import { readFile } from 'node:fs/promises';

// Inside this private SDK session only. The caller may never submit a
// continuation, a retained ID or a file reference for this transport step.
// REA owns the serialization, digest, budget envelope and cursor.
export async function completeDelivery(load, call, operation, result, retainedId, withheld = false) {
    const { parseEvidence } = await load('dist/domain/evidence.js');
    const require = condition => { if (!condition) throw new Error('Invalid retained delivery'); };
    const { summary, delivery } = result ?? {};
    const id = retainedId ?? delivery?.evidence_id;
    require(typeof id === 'string' && /^ev_[a-f0-9]{64}$/.test(id));
    const source = { kind: 'retained-evidence', evidence_id: id };
    const project = 'inspect_analysis_view';
    const kind = 'evidence-json';
    const maxBytes = 8 * 1024 * 1024;
    const limit = 128 * 1024;
    if (retainedId === undefined) {
        const { isAgentBudgetOperation } = await load('dist/domain/agentBudgetOperations.js');
        const { agentBudgetDeliverySchema } = await load('dist/domain/agentResultBudget.js');
        require(isAgentBudgetOperation(operation) && agentBudgetDeliverySchema.safeParse(delivery).success);
        require(delivery.retained === 'session' && delivery.complete_bytes > delivery.budget_bytes &&
            same(delivery.next, { operation: project, arguments: { source, view: { kind, offset: 0 }, retain_page: false } }));
        if (delivery.complete_bytes > maxBytes) throw new RangeError();
    } else require(result === undefined);
    let subject, artifact;
    function viewOf(record, view) {
        const evidence = parseEvidence(record);
        const data = evidence.normalized_result;
        if (!subject) {
            subject = evidence.subject?.identity;
            artifact = data.artifact;
        }
        require(evidence.operation === project && same(evidence.subject?.identity, subject) &&
            same(data.artifact, artifact) &&
            evidence.parameters.parent_evidence_id === id && same(evidence.parameters.view, view) &&
            data.parent_operation === operation && data.parent_evidence_id === id &&
            data.parent_digest === id.slice(3) && data.kind === view.kind && same(data.view, view));
        return data;
    }
    if (retainedId === undefined && !withheld) viewOf(summary, { kind: 'summary' });
    const parts = [];
    let offset = 0, bytes = 0, total;
    do {
        require(parts.length < Math.ceil(maxBytes / (limit - 1)));
        const view = { kind, offset, limit };
        const answer = await call(project, { source, view, retain_page: false });
        require(!answer.isError);
        const page = viewOf(answer.structuredContent, view);
        const { text, coverage } = page;
        total ??= coverage.total;
        if (total > maxBytes) throw new RangeError();
        require(typeof text === 'string' && text.length > 0 &&
            text.length <= limit && Number.isSafeInteger(total) && total <= (delivery?.complete_bytes ?? maxBytes) &&
            coverage.total === total && coverage.status === 'page' && coverage.examined === text.length);
        offset += text.length;
        bytes += Buffer.byteLength(text);
        if (bytes > maxBytes) throw new RangeError();
        require(offset <= total && bytes <= (delivery?.complete_bytes ?? maxBytes) && coverage.exhausted === (offset === total) &&
            coverage.next_offset === (offset === total ? null : offset) &&
            (offset === total || text.length >= limit - 1));
        parts.push(text);
    } while (offset < total);
    if (delivery) require(bytes === delivery.complete_bytes);
    const parent = parseEvidence(JSON.parse(parts.join('')));
    require(parent.operation === operation && parent.evidence_id === id && same(parent.subject?.identity, subject));
    return { structuredContent: parent, retainedPages: parts.length };
}

// Only an official refusal to deliver the *summary* of this successful,
// retained operation is pageable. Never turn a partial/error result into success.
export async function deliveryResult(load, call, name, result, retainedId) {
    let envelope = result?.structuredContent;
    const withheld = result?.isError === true;
    if (withheld) {
        let error;
        try { error = JSON.parse(result.content[0].text).error; } catch { return result; }
        if (error?.code !== 'resource_constraint' || error.details?.resource !== 'transport' ||
            error.details.operation !== name || error.details.partial_observation !== undefined)
            return result;
        const delivery = error.details.reported_limits?.agent_budget;
        if (!delivery) return { isError: true, retainedError: 'limit' };
        envelope = { delivery };
    }
    if (retainedId === undefined && envelope?.delivery === undefined) return result;
    try {
        return await completeDelivery(load, call, name, envelope, retainedId, withheld);
    } catch (error) {
        return { isError: true, retainedError: withheld || error instanceof RangeError ? 'limit' : 'invalid' };
    }
}

export async function reaSession(root, operations, timeout) {
    const allowed = new Set(operations);
    const controller = new AbortController();
    // An evidence session may be idle between pages. Bound each SDK call;
    // the parent enforces the absolute budget for the entire user request.
    const options = { signal: controller.signal, timeout };
    const load = relative => import(pathToFileURL(join(root, relative)).href);
    const { Client, InMemoryTransport } = await load('node_modules/@modelcontextprotocol/client/dist/index.mjs');
    const { serveStdio } = await load('node_modules/@modelcontextprotocol/server/dist/stdio.mjs');
    // The same compiled MCP entry as scripts/rea.mjs, with the isolated
    // environment supplied directly instead of loading account configuration.
    const { run } = await load('dist/mcp/main.js');
    const [local, remote] = InMemoryTransport.createLinkedPair();
    const client = new Client({ name: 'AgentApp', version: '1.0' });
    const input = createInterface({ input: process.stdin, crlfDelay: Infinity });
    input.once('close', () => controller.abort());
    let shutdown;
    try {
        // REA owns the catalog, session, providers and their cleanup. Use the
        // SDK's linked transport so previews never need permission to spawn.
        const code = await run({
            env: process.env,
            serve: (factory, settings) => serveStdio(factory, { ...settings, transport: remote }),
            captureShutdown: close => { shutdown = close; },
            registerShutdown: handler => {
                process.once('SIGTERM', handler);
                return () => process.off('SIGTERM', handler);
            },
            setExitCode: value => { process.exitCode = value; },
            writeStderr: () => {}
        });
        if (code !== 0 || !shutdown) throw new Error();
        await client.connect(local, options);
        const server = client.getServerVersion();
        const metadata = JSON.parse(await readFile(join(root, 'package.json'), 'utf8'));
        if (server?.name !== 'rea' || server.version !== metadata.version || !client.getServerCapabilities()?.tools)
            throw new Error();
        process.stdout.write('{"ready":true}\n');
        for await (const line of input) {
            const { name, arguments: args, retainedId } = JSON.parse(line);
            if (!allowed.has(name) || !args || typeof args !== 'object' || Array.isArray(args)) throw new Error();
            const deadline = performance.now() + timeout;
            const call = (tool, input) => {
                const remaining = Math.floor(deadline - performance.now());
                if (remaining <= 0) throw new Error();
                return client.callTool({ name: tool, arguments: input }, { ...options, timeout: remaining });
            };
            if (retainedId !== undefined && (!allowed.has('inspect_analysis_view') || args.detail !== undefined))
                throw new Error();
            let result = retainedId === undefined ? await call(name, args) : undefined;
            if (args.detail === undefined)
                result = await deliveryResult(load, call, name, result, retainedId);
            process.stdout.write(JSON.stringify(result) + '\n');
        }
    } finally {
        input.close();
        try { await client.close(); }
        finally { await shutdown?.(); }
    }
}

// The launcher verifies this single entry point, Node and the complete REA
// package (our cwd). No module search in the project, global SDK or subprocess.
import { randomUUID } from 'node:crypto';
import { readFile } from 'node:fs/promises';
import { createConnection } from 'node:net';
import { isAbsolute, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

const extension = 'io.modelcontextprotocol/tasks';
const leaseExtension = 'codex/connection-lease';
const leaseKey = 'codex/connectionLease';
const released = Symbol('released');
const waiting = '正在等待 REA 分析资源';
const running = 'REA 正在分析资料';
const guides = ['search_guidance', 'read_guidance_section', 'guided_workflows'];
const bundled = file => import(pathToFileURL(resolve(file)));
const object = value => value !== null && typeof value === 'object' && !Array.isArray(value);
const text = value => typeof value === 'string' && value.length > 0;

// One private connection per stdio peer. The service owns authorization,
// project snapshots, resource leases and all execution. EOF revokes the calls.
function connectService() {
    const path = process.env.AGENTAPP_REA_PIPE;
    const grant = process.env.AGENTAPP_REA_GRANT;
    delete process.env.AGENTAPP_REA_PIPE;
    delete process.env.AGENTAPP_REA_GRANT;
    if (!text(grant) || !text(path) || (process.platform === 'win32'
        ? !/^\\\\\.\\pipe\\[^\\/]+$/i.test(path) : !isAbsolute(path))) throw new Error();
    const socket = createConnection({path});
    const lifetime = new AbortController();
    const pending = new Map();
    function close() {
        if (lifetime.signal.aborted) return;
        socket.destroy();
        lifetime.abort();
        for (const {finish} of pending.values()) finish(null);
        pending.clear();
    }
    let buffer = '', paused = false;
    socket.setEncoding('utf8');
    socket.on('data', chunk => {
        buffer += chunk;
        for (;;) {
            const end = buffer.indexOf('\n');
            if (end < 0) break;
            try {
                const {id, ok, result, phase} = JSON.parse(buffer.slice(0, end));
                buffer = buffer.slice(end + 1);
                if (id === undefined && (phase === 'paused' || phase === 'resumed')) {
                    paused = phase === 'paused';
                    continue;
                }
                const request = pending.get(id);
                if (!request) throw new Error();
                if (phase === 'running' && request.started && ok === undefined) {
                    request.started();
                    request.started = undefined;
                    continue;
                }
                if (typeof ok !== 'boolean' || !object(result)) throw new Error();
                pending.delete(id);
                request.finish({ok, result});
            } catch {
                return close();
            }
        }
        if (buffer.length > 1024 * 1024) close();
    });
    socket.on('error', close).once('end', close).once('close', close);
    process.stdin.once('end', close).once('close', close);
    process.stdout.once('error', close);

    const frame = fields => Buffer.from(JSON.stringify({grant, ...fields}) + '\n', 'utf8');
    const send = fields => {
        if (!socket.destroyed) socket.write(frame(fields));
    };
    function request(id, operation, signal, started) {
        // Only the complete wire frame has an exact byte cost. An oversized
        // call must not cause the shared service to discard other requests.
        const bytes = frame({id, ...operation});
        if (bytes.length > 256 * 1024) return null;
        return new Promise(resolve => {
            if (socket.destroyed || signal?.aborted) return resolve(null);
            const cancel = () => {
                if (signal.reason !== released) send({id, op: 'cancel'});
            };
            const finish = reply => {
                signal?.removeEventListener('abort', cancel);
                resolve(reply);
            };
            pending.set(id, {finish, started});
            signal?.addEventListener('abort', cancel, {once: true});
            socket.write(bytes);
        });
    }
    return {request, closed: lifetime.signal, get paused() { return paused; },
        release: leaseId => send({op: 'release', leaseId})};
}

// Use the installed REA contracts and their scoped readers, without exposing
// the full service, its artifact resources, executable commands or prompts.
async function guidance(name, args) {
    if (name === 'guided_workflows') {
        const {accessGuidedWorkflows} = await bundled('dist/application/GuidedWorkflowAccess.js');
        return accessGuidedWorkflows(args);
    }
    const {searchGuidance, readGuidanceSection} = await bundled('dist/application/GuidanceAccess.js');
    const {ArtifactResourceScope} = await bundled('dist/resources/index.js');
    const scope = new ArtifactResourceScope();
    try {
        return await (name === 'search_guidance' ? searchGuidance : readGuidanceSection)(args, scope);
    } finally {
        await scope.close();
    }
}

// Only correlate fields supplied by the MCP client, never tool arguments.
// Direct calls may lack the model's session/call identifiers.
function identity(meta) {
    return ['threadId', 'sessionId', 'callId'].map(key => {
        const value = meta?.[key];
        if (value === undefined) return null;
        if (!text(value) || value.length > 512 || value.includes('\0') || !value.isWellFormed()) throw new Error();
        return value;
    });
}

function implementation(sdk, z, service, tools, modern) {
    const {Server, ProtocolError, ProtocolErrorCode, CLIENT_CAPABILITIES_META_KEY} = sdk;
    const capabilities = {tools: {}};
    if (modern) capabilities.extensions = {[extension]: {}, [leaseExtension]: {}};
    const server = new Server({name: 'rea', version: '7.1.0'}, {capabilities});
    const invalid = () => { throw new ProtocolError(ProtocolErrorCode.InvalidParams, 'Invalid REA request'); };
    const negotiated = (req, key) => modern && object(req.envelope?.[CLIENT_CAPABILITIES_META_KEY]?.extensions?.[key]);
    const leases = new Map();
    let pooled = false;
    const owner = req => {
        if (service.closed.aborted) invalid();
        const id = req._meta?.[leaseKey];
        const lease = leases.get(id);
        if (pooled || id !== undefined || negotiated(req, leaseExtension)) {
            if (!lease || !negotiated(req, leaseExtension)) invalid();
        }
        try { return {scope: identity(req._meta), lease}; } catch { return invalid(); }
    };
    const output = (data, ok = true) => server.projectCallToolResult({
        content: [{type: 'text', text: JSON.stringify(data)}],
        ...(ok ? {structuredContent: data} : {isError: true}),
    });
    const failure = code => output({ok: false, code}, false);

    // SEP-2663 is an explicit extension on SDK 2.4.0. Share the original
    // operation and its receipt only inside this negotiated connection.
    const receipts = new Map();
    // No terminal payload may outlive the authority which produced it.
    service.closed.addEventListener('abort', () => {
        for (const receipt of receipts.values()) clearTimeout(receipt.expiry);
        receipts.clear();
        leases.clear();
    }, {once: true});
    if (modern) {
        // Codex's connection pool owns the IDs and lifetime. Catalog reads
        // happen before open. Resource ownership is per lease, not per pipe.
        const leaseSchema = {params: z.object({leaseId: z.string().uuid()})};
        server.setRequestHandler('codex/connection/open', leaseSchema, ({leaseId}, {mcpReq}) => {
            if (service.closed.aborted || !negotiated(mcpReq, leaseExtension) || leases.has(leaseId)) invalid();
            pooled = true;
            leases.set(leaseId, {id: leaseId, controller: new AbortController()});
            return {};
        });
        server.setRequestHandler('codex/connection/release', leaseSchema, ({leaseId}, {mcpReq}) => {
            const lease = leases.get(leaseId);
            if (!negotiated(mcpReq, leaseExtension) || !lease) invalid();
            leases.delete(leaseId);
            lease.controller.abort(released);
            service.release(leaseId);
            for (const [id, receipt] of receipts) {
                if (receipt.lease !== lease) continue;
                clearTimeout(receipt.expiry);
                receipts.delete(id);
            }
            return {};
        });
        const schema = {params: z.object({taskId: z.string().uuid()})};
        const lookup = (id, req) => {
            const receipt = receipts.get(id);
            const {scope, lease} = owner(req);
            if (!negotiated(req, extension) || !receipt || receipt.lease !== lease
                || receipt.scope.some((value, i) => value !== scope[i])) invalid();
            return receipt;
        };
        server.setRequestHandler('tasks/get', schema, ({taskId}, {mcpReq}) => {
            const receipt = lookup(taskId, mcpReq);
            if (service.paused) invalid();
            return receipt.value;
        });
        server.setRequestHandler('tasks/cancel', schema, async ({taskId}, {mcpReq}) => {
            const receipt = lookup(taskId, mcpReq);
            receipt.controller.abort();
            await receipt.done;
            if (!receipts.has(taskId)) invalid();
            if (receipt.value.status !== 'cancelled')
                throw new ProtocolError(ProtocolErrorCode.InternalError, 'REA cancellation was not confirmed');
            return {};
        });
    }

    server.setRequestHandler('tools/list', () => ({tools}));
    server.setRequestHandler('tools/call', async ({params}, {mcpReq}) => {
        const {name, arguments: args = {}} = params;
        if (!object(args)) invalid();
        const {scope, lease} = owner(mcpReq);
        const signal = AbortSignal.any([service.closed, mcpReq.signal, ...(lease ? [lease.controller.signal] : [])]);
        if (guides.includes(name)) {
            try {
                const guide = await guidance(name, args);
                if (signal.aborted) return failure('CANCELLED');
                return guide.ok ? output(guide.value) : failure('REA_GUIDANCE_INPUT');
            } catch {
                return failure('REA_GUIDANCE_UNAVAILABLE');
            }
        }
        if (name !== 'rea_inspect') invalid();
        const [threadId] = scope;
        if (!threadId?.trim()) invalid();
        if (service.paused) return failure('INVALID_WORKSPACE');
        const id = randomUUID();
        const operation = {op: 'inspect', args, threadId, ...(lease && {leaseId: lease.id})};
        const resultOf = reply => reply ? output(reply.result, reply.ok) : failure('REA_SERVICE_DISCONNECTED');
        if (!negotiated(mcpReq, extension)) {
            const progressToken = mcpReq._meta?.progressToken;
            const progress = (progress, message) => {
                if (progressToken !== undefined && !signal.aborted)
                    return mcpReq.notify({method: 'notifications/progress',
                        params: {progressToken, progress, message}}).catch(() => {});
            };
            const pending = service.request(id, operation, signal, () => progress(1, running));
            if (!pending) return failure('REA_REQUEST_TOO_LARGE');
            await progress(0, waiting);
            const reply = await pending;
            if (service.paused || service.closed.aborted || lease?.controller.signal.aborted)
                return failure('INVALID_WORKSPACE');
            return resultOf(reply);
        }

        const start = Date.now();
        const now = new Date(start).toISOString();
        const initial = {taskId: id, status: 'working', statusMessage: waiting,
            createdAt: now, lastUpdatedAt: now, pollIntervalMs: 250, ttlMs: null};
        const controller = new AbortController();
        const receipt = {scope, lease, controller, value: initial};
        const stop = AbortSignal.any([controller.signal, signal]);
        const pending = service.request(id, operation, stop, () => {
            if (!stop.aborted) receipt.value = {...initial, statusMessage: running, lastUpdatedAt: new Date().toISOString()};
        });
        if (!pending) return failure('REA_REQUEST_TOO_LARGE');
        receipts.set(id, receipt);
        receipt.done = pending.then(reply => {
            if (!receipts.has(id)) return;
            const retain = 60_000;
            const cancelled = reply && !reply.ok && reply.result.code === 'CANCELLED';
            const status = cancelled ? 'cancelled' : stop.aborted && !reply?.ok ? 'failed' : 'completed';
            const end = Date.now();
            receipt.value = {taskId: id, status, createdAt: now, lastUpdatedAt: new Date(end).toISOString(),
                ttlMs: end - start + retain, ...(status === 'completed' && {result: resultOf(reply)}),
                ...(status === 'failed' && {error: {code: ProtocolErrorCode.InternalError,
                    message: 'REA cancellation was not confirmed', data: reply?.result}})};
            receipt.expiry = setTimeout(() => receipts.delete(id), retain).unref();
        });
        return {...initial, resultType: 'task', content: []};
    });
    return server;
}

async function main() {
    const service = connectService();
    const [sdk, {serveStdio}, z, catalog, definition] = await Promise.all([
        bundled('node_modules/@modelcontextprotocol/server/dist/index.mjs'),
        bundled('node_modules/@modelcontextprotocol/server/dist/stdio.mjs'),
        bundled('node_modules/zod/index.js'),
        readFile('dist/mcp-catalog.json', 'utf8').then(JSON.parse),
        service.request(randomUUID(), {op: 'definition'}),
    ]);
    const inspect = definition?.result;
    if (!definition?.ok || inspect?.name !== 'rea_inspect' || inspect.inputSchema?.type !== 'object'
        || catalog.info?.version !== '7.1.0') throw new Error();
    const tools = [{...inspect, annotations: {readOnlyHint: true, destructiveHint: false, openWorldHint: false}},
        ...guides.map(name => {
            const {description, inputSchema, outputSchema, annotations} = catalog.tools.find(t => t.name === name);
            return {name, description, inputSchema, outputSchema, annotations};
        })];
    if (service.closed.aborted) throw new Error();
    const wire = serveStdio(({era}) => implementation(sdk, z, service, tools, era === 'modern'));
    service.closed.addEventListener('abort', () => {
        wire.close().finally(() => process.stdin.destroy()).catch(() => {});
    }, {once: true});
}

main().catch(() => {
    process.stderr.write('REA MCP startup failed.\n');
    process.exit(1);
});

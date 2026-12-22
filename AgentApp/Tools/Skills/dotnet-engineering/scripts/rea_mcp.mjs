// Embedded by both hosts, with no standalone command or tool-name interface.
// The parent supplies its verified package, fixed operations and isolated Node
// permissions. A private pipe carries one synchronous operation at a time.
import { join } from 'node:path';
import { createInterface } from 'node:readline';
import { pathToFileURL } from 'node:url';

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
        if (server?.name !== 'rea' || server.version !== '7.1.0' || !client.getServerCapabilities()?.tools)
            throw new Error();
        process.stdout.write('{"ready":true}\n');
        for await (const line of input) {
            const { name, arguments: args } = JSON.parse(line);
            if (!allowed.has(name) || !args || typeof args !== 'object' || Array.isArray(args)) throw new Error();
            const result = await client.callTool({ name, arguments: args }, options);
            process.stdout.write(JSON.stringify(result) + '\n');
        }
    } finally {
        input.close();
        try { await client.close(); }
        finally { await shutdown?.(); }
    }
}

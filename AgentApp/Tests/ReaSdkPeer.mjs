// The stdio App Server fixture delegates only to the official installed SDK.
// Its parent supplies the volatile registration over a private stdin pipe.
import { createInterface } from 'node:readline';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

const sdk = name => import(pathToFileURL(resolve('node_modules/@modelcontextprotocol/client/dist', name)));
const input = createInterface({ input: process.stdin })[Symbol.asyncIterator]();
const [{ Client }, { StdioClientTransport }] = await Promise.all([sdk('index.mjs'), sdk('stdio.mjs')]);
const client = new Client({name: 'desktop-integration', version: '1.0.0'});
try {
    const { command, args, env, cwd } = JSON.parse((await input.next()).value);
    function deliver(result) {
        const text = JSON.stringify(result);
        if (text.includes(env.AGENTAPP_REA_GRANT) || text.includes(JSON.stringify(env.AGENTAPP_REA_PIPE).slice(1, -1)))
            throw new Error();
        process.stdout.write(text + '\n');
    }
    await client.connect(new StdioClientTransport({ command, args, env, cwd, stderr: 'ignore' }));
    deliver(await client.listTools());
    for await (const line of input) {
        const { arguments: request, threadId, sessionId, callId } = JSON.parse(line);
        const result = await client.callTool({name: 'rea_inspect', arguments: request,
                                              _meta: {threadId, sessionId, callId}});
        deliver(result);
    }
} catch {
    process.exitCode = 2; // Never propagate transport details to diagnostics.
} finally {
    await client.close();
    process.stdin.destroy();
}

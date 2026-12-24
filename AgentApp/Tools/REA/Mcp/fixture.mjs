// Independent TestHost-only peer. No project access, grant or REA service.
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

const sdk = file => import(pathToFileURL(resolve('node_modules/@modelcontextprotocol/server/dist', file)));
const {Server, ProtocolError, ProtocolErrorCode} = await sdk('index.mjs');
const {serveStdio} = await sdk('stdio.mjs');
serveStdio(() => {
    const server = new Server({name: 'fixture', version: '1.0.0'}, {capabilities: {tools: {}}});
    server.setRequestHandler('tools/list', () => ({tools: [{
        name: 'echo', description: 'Return the supplied test text unchanged.',
        inputSchema: {type: 'object', properties: {text: {type: 'string'}}, required: ['text'], additionalProperties: false},
        annotations: {readOnlyHint: true, openWorldHint: false},
    }]}));
    server.setRequestHandler('tools/call', ({params}) => {
        const {name, arguments: args} = params;
        if (name !== 'echo' || typeof args?.text !== 'string' || Object.keys(args).length !== 1)
            throw new ProtocolError(ProtocolErrorCode.InvalidParams, 'Expected echo with text');
        return server.projectCallToolResult({
            content: [{type: 'text', text: args.text}], structuredContent: {text: args.text},
        });
    });
    return server;
});

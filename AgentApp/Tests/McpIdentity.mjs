// SDK peer for the real Codex task and lease identity test. This peer does
// not have REA access. Only equality flags are exported, never lease values.
import { randomUUID } from 'node:crypto';
import { appendFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
const bundled = p => import(pathToFileURL(resolve('node_modules', p)));
const {Server} = await bundled('@modelcontextprotocol/server/dist/index.mjs');
const {serveStdio} = await bundled('@modelcontextprotocol/server/dist/stdio.mjs');
const z = await bundled('zod/index.js');
const log = flags => appendFileSync(process.argv[2], JSON.stringify(flags) + '\n');
const fields = ['threadId','sessionId','callId','codex/connectionLease'];
serveStdio(({era}) => {
    const server = new Server({name:'identity',version:'1.0.0'}, {capabilities:{tools:{}, extensions:{
        'io.modelcontextprotocol/tasks':{},'codex/connection-lease':{}}}});
    const leases = new Set();
    const tasks = new Map();
    const lease = {params:z.object({leaseId:z.string()})};
    const task = {params:z.object({taskId:z.string()})};
    server.setRequestHandler('codex/connection/open',lease,({leaseId}) => {
        log({event:'open',new:!leases.has(leaseId),era});
        leases.add(leaseId);
        return {};
    });
    server.setRequestHandler('codex/connection/release',lease,({leaseId}) => {
        log({event:'release',known:leases.delete(leaseId)});
        return {};
    });
    server.setRequestHandler('tools/list',() => ({tools:[{name:'observe', description:'Local task progress test',
        inputSchema:{type:'object',properties:{hold:{type:'boolean'}},required:['hold'],additionalProperties:false},
        annotations:{readOnlyHint:true, openWorldHint:false}}]}));
    server.setRequestHandler('tools/call',({params},{mcpReq}) => {
        const meta = mcpReq._meta || {};
        const taskId = randomUUID();
        const state = {taskId,status:'working',createdAt:new Date().toISOString(),lastUpdatedAt:new Date().toISOString(),
                       statusMessage:'pending',ttlMs:null,pollIntervalMs:100};
        const hold = params.arguments.hold;
        tasks.set(taskId,{meta,state,hold});
        log({event:'call',hold,live:leases.has(meta[fields[3]]),present:fields.map(k=>!!meta[k]),
             expectedCall:meta.callId===(hold ? 'hold-call':'ok-call')});
        return {...state,resultType:'task', content:[]};
    });
    for (const action of ['get','cancel']) {
        server.setRequestHandler('tasks/'+action,task,({taskId},{mcpReq}) => {
            const {meta,state,hold} = tasks.get(taskId);
            log({event:action,hold,live:leases.has(meta[fields[3]]),same:fields.map(k=>meta[k]===mcpReq._meta?.[k])});
            if (action==='cancel') return {};
            if (hold) return state;
            return {...state,status:'completed', result:server.projectCallToolResult({
                content:[{type:'text',text:'identity-ok'}],structuredContent:{value:'identity-ok'}})};
        });
    }
    return server;
});

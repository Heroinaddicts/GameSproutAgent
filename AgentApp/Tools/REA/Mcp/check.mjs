// Offline wire regression. Uses the pinned SDK and REA guide readers; only
// the service pipe is a fixture. The integrated suite runs the real executor.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { once } from 'node:events';
import { createServer } from 'node:net';
import { isAbsolute, join } from 'node:path';
import { createInterface } from 'node:readline';
import { fileURLToPath } from 'node:url';

const [pkg, folder = fileURLToPath(new URL('.', import.meta.url))] = process.argv.slice(2);
assert.ok(isAbsolute(pkg) && isAbsolute(folder));
const pipe = (process.platform === 'win32' ? '\\\\.\\pipe\\' : '/tmp/') + 'agentapp-test-' + randomUUID();
const grant = randomUUID();
const service = createServer();
service.listen(pipe);
await once(service, 'listening');

const definition = {name: 'rea_inspect', description: 'Offline test', inputSchema: {
    type: 'object', additionalProperties: false, properties: {view: {type: 'string'}}}};
const calls = new Map();
const cancelled = [];
const directCancellation = Promise.withResolvers();
const released = [];
const write = (stream, fields) => stream.write(JSON.stringify(fields) + '\n');
service.on('connection', socket => {
    createInterface({input: socket}).on('line', line => {
        const {id, op, args, grant: received, threadId, leaseId} = JSON.parse(line);
        assert.equal(grant, received);
        const send = (ok, result) => {
            if (calls.has(id)) calls.get(id).settled = true;
            write(socket, {id, ok, result});
        };
        if (op === 'definition') return send(true, definition);
        if (op === 'release') {
            assert.equal(id, undefined);
            released.push(leaseId);
            for (const call of calls.values())
                if (!call.settled && call.leaseId === leaseId && call.socket === socket)
                    call.send(false, {ok: false, code: 'CANCELLED'});
            return;
        }
        if (op === 'cancel') {
            assert.equal(calls.get(id)?.socket, socket);
            assert.ok(!cancelled.includes(id));
            cancelled.push(id);
            if (calls.get(id).args.view === 'cancel-direct') directCancellation.resolve(id);
            if (calls.get(id).args.view === 'stop-failed')
                return send(false, {ok: false, code: 'PROCESS_STOP_FAILED', message: '停止失败'});
            return send(false, {ok: false, code: 'CANCELLED', message: '已取消'});
        }
        assert.equal(op, 'inspect');
        assert.ok(!calls.has(id));
        assert.equal(threadId, args.view === 'held-b' ? 'root-b' : 'root-a');
        calls.set(id, {socket, args, send, leaseId});
        if (args.view === 'quick') {
            write(socket, {id, phase: 'running'});
            send(true, {ok: true, view: args.view});
        }
        if (args.view === 'reject') send(false, {ok: false, code: 'INVALID_INPUT', message: '拒绝'});
        if (args.view === 'pause') {
            write(socket, {phase: 'paused'});
            send(true, {ok: true, view: 'withheld'});
        }
    });
});

const extension = 'io.modelcontextprotocol/tasks';
const leaseExtension = 'codex/connection-lease';
const leaseKey = 'codex/connectionLease';
const client = {name: 'wire-test', version: '1.0.0'};
async function exercise(name, run) {
    const entry = join(folder, name);
    const child = spawn(process.execPath, ['--permission', '--allow-fs-read=' + pkg, '--allow-fs-read=' + entry,
        '--no-addons', '--no-global-search-paths', '--disallow-code-generation-from-strings',
        '--max-old-space-size=192', entry], {windowsHide: true, cwd: pkg,
        env: name === 'server.mjs' ? {AGENTAPP_REA_PIPE: pipe, AGENTAPP_REA_GRANT: grant} : {}});
    const exit = once(child, 'exit');
    const lines = createInterface({input: child.stdout})[Symbol.asyncIterator]();
    let diagnostic = '';
    child.stderr.on('data', data => { diagnostic += data; });
    const timeout = setTimeout(() => child.kill(), 25000);
    const send = (id, method, params = {}, caps = {}) => write(child.stdin, {jsonrpc: '2.0', id, method,
        params: {...params, _meta: {'io.modelcontextprotocol/protocolVersion': '2026-07-28',
            'io.modelcontextprotocol/clientInfo': client,
            'io.modelcontextprotocol/clientCapabilities': caps, ...params._meta}}});
    async function receive(id) {
        const {value} = await lines.next();
        assert.ok(value && !value.includes(grant) && !value.includes(pipe), 'missing or unsafe MCP reply, id=' + id);
        const row = JSON.parse(value);
        assert.equal(row.id, id, JSON.stringify(row));
        return row;
    }
    try {
        send(1, 'server/discover');
        const discovery = (await receive(1)).result;
        assert.deepEqual(discovery.supportedVersions, ['2026-07-28']);
        send(2, 'tools/list');
        const {tools} = (await receive(2)).result;
        await run(send, receive, discovery.capabilities, tools, exit);
    } finally {
        child.stdin.end();
        const [code] = await exit;
        clearTimeout(timeout);
        assert.ok(!diagnostic.includes(grant) && !diagnostic.includes(pipe));
        assert.equal(code, 0, diagnostic.slice(0, 400));
    }
}

try {
    await exercise('fixture.mjs', async (send, receive, caps, tools) => {
        assert.deepEqual(tools.map(t => t.name), ['echo']);
        send(3, 'tools/call', {name: 'echo', arguments: {text: 'echo-检查'}});
        const {result} = await receive(3);
        assert.equal(result.structuredContent.text, 'echo-检查');
        assert.deepEqual(result.content, [{type: 'text', text: 'echo-检查'}]);
    });
    await exercise('server.mjs', async (send, receive, caps, tools, exit) => {
        assert.deepEqual(caps.extensions[extension], {});
        assert.deepEqual(tools.map(t => t.name), ['rea_inspect', 'search_guidance', 'read_guidance_section', 'guided_workflows']);
        assert.deepEqual(tools[0].inputSchema, definition.inputSchema);
        assert.ok(!caps.resources && !caps.prompts);
        send(3, 'tools/call', {name: 'search_guidance', arguments: {query: 'overview'}});
        const search = (await receive(3)).result.structuredContent;
        assert.equal(search.source, 'installed_rea_guidance');
        const locator = search.matches[0].locator;
        assert.ok(locator);
        send(4, 'tools/call', {name: 'read_guidance_section', arguments: {locator}});
        assert.equal((await receive(4)).result.structuredContent.content_kind, 'documentation');
        send(5, 'tools/call', {name: 'guided_workflows', arguments: {action: 'list'}});
        assert.ok((await receive(5)).result.structuredContent.workflows.length > 0);
        send(6, 'tools/call', {name: 'not_registered', arguments: {}});
        assert.equal((await receive(6)).error.code, -32602);
        send(7, 'resources/list');
        assert.equal((await receive(7)).error.code, -32601);

        const meta = {threadId: 'root-a', sessionId: 'scope-a', callId: 'request-a'};
        const call = (view, _meta = meta) => ({name: 'rea_inspect', arguments: {view}, _meta});
        const ext = {extensions: {[extension]: {}}};
        send(8, 'tools/call', call('hold'), ext);
        const task = (await receive(8)).result;
        assert.equal(task.resultType, 'task');
        assert.equal(task.status, 'working');
        assert.match(task.statusMessage, /等待/);
        const get = {taskId: task.taskId, _meta: meta};
        send(60, 'tools/call', call('missing-thread', {}), ext);
        assert.equal((await receive(60)).error.code, -32602);
        const tooLarge = '字'.repeat(87370);
        assert.ok(Buffer.byteLength(JSON.stringify({view: tooLarge})) < 256 * 1024);
        send(61, 'tools/call', call(tooLarge), ext);
        const oversized = (await receive(61)).result;
        assert.ok(oversized.isError && !oversized.taskId);
        assert.equal(JSON.parse(oversized.content[0].text).code, 'REA_REQUEST_TOO_LARGE');
        send(62, 'tools/call', call(tooLarge));
        assert.equal((await receive(62)).result.isError, true);
        send(9, 'tasks/get', {...get, _meta: {...meta, threadId: 'other'}}, ext);
        assert.equal((await receive(9)).error.code, -32602);
        send(10, 'tasks/get', get);
        assert.equal((await receive(10)).error.code, -32602);
        send(11, 'tasks/get', get, ext);
        assert.equal((await receive(11)).result.status, 'working');
        send(12, 'tools/call', call('quick', {threadId: 'root-a', progressToken: 0}));
        const progress = await receive();
        assert.equal(progress.method, 'notifications/progress');
        assert.equal(progress.params.progressToken, 0);
        const running = await receive();
        assert.equal(running.params.progress, 1);
        assert.match(running.params.message, /正在分析/);
        assert.equal((await receive(12)).result.structuredContent.view, 'quick');
        assert.deepEqual(calls.get(task.taskId).args, {view: 'hold'});
        write(calls.get(task.taskId).socket, {id: task.taskId, phase: 'running'});
        for (let i = 0; ; i++) {
            send(100 + i, 'tasks/get', get, ext);
            const state = (await receive(100 + i)).result;
            if (state.statusMessage === running.params.message) break;
            await new Promise(resolve => setTimeout(resolve, state.pollIntervalMs));
        }
        calls.get(task.taskId).send(true, {ok: true, view: 'hold'});
        for (let i = 0; ; i++) {
            send(13 + i, 'tasks/get', get, ext);
            const state = (await receive(13 + i)).result;
            if (state.status === 'working') {
                await new Promise(resolve => setTimeout(resolve, state.pollIntervalMs));
                continue;
            }
            assert.equal(state.status, 'completed');
            assert.equal(state.result.structuredContent.view, 'hold');
            break;
        }
        // The service stream orders the pause before a late direct result,
        // and the resume before an independent in-flight call is settled.
        send(63, 'tools/call', call('marker'));
        send(64, 'tools/call', call('pause'));
        const withheld = (await receive(64)).result;
        assert.ok(withheld.isError && !withheld.structuredContent);
        assert.deepEqual(JSON.parse(withheld.content[0].text), {ok: false, code: 'INVALID_WORKSPACE'});
        send(65, 'tasks/get', get, ext);
        assert.equal((await receive(65)).error.code, -32602);
        send(66, 'tools/call', call('unverified'), ext);
        const denied = (await receive(66)).result;
        assert.ok(denied.isError && !denied.taskId);
        const marker = [...calls.values()].find(c => c.args.view === 'marker');
        write(marker.socket, {phase: 'resumed'});
        marker.send(false, {ok: false, code: 'CANCELLED'});
        assert.ok((await receive(63)).result.isError);
        send(67, 'tasks/get', get, ext);
        assert.equal((await receive(67)).result.result.structuredContent.view, 'hold');
        send(20, 'tools/call', call('cancel'), ext);
        const {taskId} = (await receive(20)).result;
        send(21, 'tasks/cancel', {taskId, _meta: meta}, ext);
        assert.equal((await receive(21)).result.resultType, 'complete');
        send(22, 'tasks/get', {taskId, _meta: meta}, ext);
        assert.equal((await receive(22)).result.status, 'cancelled');
        assert.deepEqual(cancelled, [taskId]);
        send(23, 'tools/call', call('reject'));
        assert.equal((await receive(23)).result.isError, true);
        send(50, 'tools/call', call('stop-failed'), ext);
        const failed = (await receive(50)).result.taskId;
        send(51, 'tasks/cancel', {taskId: failed, _meta: meta}, ext);
        assert.equal((await receive(51)).error.code, -32603);
        send(52, 'tasks/get', {taskId: failed, _meta: meta}, ext);
        const failure = (await receive(52)).result;
        assert.equal(failure.status, 'failed');
        assert.equal(failure.error.data.code, 'PROCESS_STOP_FAILED');
        send(68, 'tools/call', call('cancel-direct', {...meta, progressToken: 68}));
        assert.equal((await receive()).params.progressToken, 68);
        send(undefined, 'notifications/cancelled', {requestId: 68});
        const direct = await Promise.race([directCancellation.promise, exit.then(() => null)]);
        assert.ok(direct, 'SDK did not cancel the synchronous call');
        assert.deepEqual(caps.extensions[leaseExtension], {});
        const a = randomUUID(), b = randomUUID();
        const both = {extensions: {[extension]: {}, [leaseExtension]: {}}};
        const open = 'codex/connection/open', release = 'codex/connection/release';
        const first = {...meta, [leaseKey]: a}, second = {threadId: 'root-b', [leaseKey]: b};
        send(24, open, {leaseId: a});
        assert.equal((await receive(24)).error.code, -32602);
        send(25, open, {leaseId: a}, both);
        assert.equal((await receive(25)).result.resultType, 'complete');
        send(26, open, {leaseId: b}, both);
        assert.equal((await receive(26)).result.resultType, 'complete');
        send(27, 'tools/call', call('unscoped'), both);
        assert.equal((await receive(27)).error.code, -32602);
        send(28, 'tools/call', call('held-a', first), both);
        send(29, 'tools/call', call('held-b', second), both);
        const ta = (await receive(28)).result.taskId;
        const tb = (await receive(29)).result.taskId;
        send(30, 'tasks/get', {taskId: ta, _meta: {...first, [leaseKey]: b}}, both);
        assert.equal((await receive(30)).error.code, -32602);
        send(31, 'tasks/cancel', {taskId: tb, _meta: {...second, threadId: 'root-a'}}, both);
        assert.equal((await receive(31)).error.code, -32602);
        send(32, release, {leaseId: a}, both);
        assert.equal((await receive(32)).result.resultType, 'complete');
        send(33, 'tasks/get', {taskId: ta, _meta: first}, both);
        assert.equal((await receive(33)).error.code, -32602);
        send(34, 'tasks/get', {taskId: tb, _meta: second}, both);
        assert.equal((await receive(34)).result.status, 'working');
        send(35, 'tasks/cancel', {taskId: tb, _meta: second}, both);
        assert.equal((await receive(35)).result.resultType, 'complete');
        assert.deepEqual(cancelled, [taskId, failed, direct, tb]);
        assert.equal(calls.get(ta).leaseId, a);
        assert.equal(calls.get(tb).leaseId, b);
        assert.deepEqual(released, [a]);
        send(36, 'tasks/get', {taskId: tb, _meta: second}, both);
        assert.equal((await receive(36)).result.status, 'cancelled');
        send(37, release, {leaseId: b}, both);
        assert.equal((await receive(37)).result.resultType, 'complete');
        send(38, 'tasks/get', {taskId: tb, _meta: second}, both);
        assert.equal((await receive(38)).error.code, -32602);
        // The private service owns authorization. Keep the stdio client
        // alive and verify that service EOF revokes the entire peer.
        calls.get(tb).socket.end();
        assert.deepEqual(await exit, [0, null]);
        assert.deepEqual(released, [a, b]);
    });
    assert.deepEqual([...calls.values()].map(c => c.args.view),
        ['hold', 'quick', 'marker', 'pause', 'cancel', 'reject', 'stop-failed', 'cancel-direct', 'held-a', 'held-b']);
    console.log('REA MCP SDK, documentation, concurrent requests, Tasks, lease isolation, cancellation and second peer passed.');
} finally {
    service.close();
}

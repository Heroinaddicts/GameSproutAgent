// Offline Codex app-server integration. No turns, remote provider or model.
// The QA-only stdio observer forwards frames verbatim to the production entry.
// Only MCP method names and synthetic ownership fields go to the fixture.
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { randomUUID } from 'node:crypto';
import { once } from 'node:events';
import { mkdir, mkdtemp, rm } from 'node:fs/promises';
import { createConnection, createServer } from 'node:net';
import { isAbsolute, join } from 'node:path';
import { createInterface } from 'node:readline';

const entry = join(import.meta.dirname, 'server.mjs');
const send = (stream, row) => stream.write(JSON.stringify(row) + '\n');

async function observe() {
    const wire = createConnection(process.env.AGENTAPP_REA_PIPE);
    const peer = spawn(process.execPath, ['--permission', '--allow-fs-read=' + process.cwd(),
        '--allow-fs-read=' + entry, '--no-addons', '--no-global-search-paths',
        '--disallow-code-generation-from-strings', '--max-old-space-size=192', entry],
        {windowsHide: true, stdio: ['pipe', 'pipe', 'inherit']});
    const exit = once(peer, 'exit');
    peer.stdout.pipe(process.stdout);
    createInterface({input: process.stdin}).on('line', line => {
        const {method, params} = JSON.parse(line);
        const meta = params?._meta;
        if (['tools/call', 'tasks/get', 'tasks/cancel'].includes(method)) {
            send(wire, {op: 'observe', method, taskId: params.taskId, threadId: meta?.threadId,
                leaseId: meta?.['codex/connectionLease'], sessionId: meta?.sessionId, callId: meta?.callId});
        }
    });
    process.stdin.pipe(peer.stdin);
    const [code] = await exit;
    wire.end();
    process.exitCode = code ?? 1;
}

async function integration(pkg, codex, scratch) {
    assert.ok([pkg, codex, scratch].every(isAbsolute));
    const home = await mkdtemp(join(scratch, 'mcp-native-'));
    const cwd = join(home, 'project');
    await mkdir(cwd);
    const proxy = 'http://127.0.0.1:9';
    const env = {CODEX_HOME: home, USERPROFILE: home, HOME: home, APPDATA: home, LOCALAPPDATA: home,
        TEMP: home, TMP: home, TMPDIR: home, GIT_CONFIG_NOSYSTEM: '1', HTTP_PROXY: proxy,
        HTTPS_PROXY: proxy, ALL_PROXY: proxy, NO_PROXY: '127.0.0.1,localhost'};
    if (process.platform === 'win32') Object.assign(env, {SystemRoot: process.env.SystemRoot,
        WINDIR: process.env.SystemRoot, ComSpec: join(process.env.SystemRoot, 'System32', 'cmd.exe')});
    const pipe = process.platform === 'win32' ? '\\\\.\\pipe\\rea-qa-' + randomUUID() : join(home, 'test.sock');
    const grant = randomUUID();
    const seen = [], requests = [], cancellations = [];
    const stopped = Promise.withResolvers();
    const service = createServer(socket => {
        createInterface({input: socket}).on('line', line => {
            const frame = JSON.parse(line);
            const {id, op, args, threadId, leaseId} = frame;
            if (op === 'observe') return seen.push(frame);
            assert.equal(frame.grant, grant);
            if (op === 'definition') return send(socket, {id, ok: true, result: {name: 'rea_inspect',
                description: 'Offline test', inputSchema: {type: 'object', properties: {view: {type: 'string'}}}}});
            if (op === 'release') return;
            if (op === 'cancel') {
                cancellations.push(id);
                send(socket, {id, ok: false, result: {ok: false, code: 'CANCELLED'}});
                stopped.resolve(true);
                return;
            }
            assert.equal(op, 'inspect');
            requests.push({id, threadId, leaseId, socket});
            send(socket, {id, phase: 'running'});
            if (args.view !== 'hold') send(socket, {id, ok: true, result: {ok: true, view: args.view}});
        });
    });
    service.listen(pipe);
    await once(service, 'listening');
    const argv = ['-c', 'features.mcp_2026_07_28=true', '-c', 'features.plugins=false',
        '-c', 'analytics.enabled=false', '-c', 'check_for_update_on_startup=false'];
    if (process.platform === 'win32') argv.push('-c', 'windows.sandbox="unelevated"');
    const child = spawn(codex, [...argv, 'app-server', '--listen', 'stdio://'], {cwd: home, env, windowsHide: true});
    const exit = once(child, 'exit');
    child.stderr.resume();
    const lines = createInterface({input: child.stdout})[Symbol.asyncIterator]();
    let seq = 0;
    async function request(method, params, expectError = false) {
        const id = ++seq;
        send(child.stdin, {id, method, params});
        for (;;) {
            const {value} = await lines.next();
            assert.ok(value && !value.includes(grant), 'no safe reply for ' + method);
            const reply = JSON.parse(value);
            if (reply.id !== id) continue;
            assert.equal(Boolean(reply.error), expectError, method + ': ' + JSON.stringify(reply.error));
            return reply.result;
        }
    }
    const limit = setTimeout(() => { stopped.resolve(false); child.kill(); }, 25000);
    try {
        await request('initialize', {clientInfo: {name: 'gamesprout_agent', version: '1.0'},
            capabilities: {experimentalApi: true, requiredHumanApproval: true, optOutNotificationMethods: ['turn/diff/updated']}});
        send(child.stdin, {method: 'initialized'});
        const start = async () => (await request('thread/start', {cwd, model: 'test-only', modelProvider: 'offline',
            sandbox: 'read-only', approvalPolicy: 'on-request',
            config: {model_providers: {offline: {name: 'offline', base_url: proxy + '/v1', wire_api: 'responses',
                requires_openai_auth: false, supports_websockets: false}}, mcp_servers: {rea: {
                command: process.execPath, args: ['--no-global-search-paths', import.meta.filename, '--observe'], cwd: pkg,
                env: {AGENTAPP_REA_PIPE: pipe, AGENTAPP_REA_GRANT: grant}, enabled: true, required: true,
                startup_readiness: 'connection', startup_timeout_sec: 10, tool_timeout_sec: 2,
                enabled_tools: ['rea_inspect']}}}})).thread.id;
        const a = await start(), b = await start();
        assert.notEqual(a, b);
        const call = (threadId, view, meta) => request('mcpServer/tool/call',
            {threadId, server: 'rea', tool: 'rea_inspect', arguments: {view}, _meta: meta}, view === 'hold');
        assert.equal((await call(a, 'one')).structuredContent.view, 'one');
        const meta = {sessionId: 'session', callId: 'cancel-this'};
        await call(b, 'hold', meta);
        assert.ok(await stopped.promise, 'missing service cancellation');
        assert.equal((await call(a, 'two')).structuredContent.view, 'two');
        assert.deepEqual(requests.map(r => r.threadId), [a, b, a]);
        const [first, held, last] = requests;
        assert.ok(first.socket === held.socket && last.socket === first.socket, 'pool did not reuse the connection');
        assert.ok(held.leaseId && first.leaseId && first.leaseId !== held.leaseId && last.leaseId === first.leaseId);
        assert.deepEqual(cancellations, [held.id]);
        for (const req of requests) {
            const checks = seen.filter(r => r.taskId === req.id);
            assert.ok(checks.some(r => r.method === 'tasks/get'));
            assert.equal(checks.filter(r => r.method === 'tasks/cancel').length, Number(req === held));
            for (const check of checks) {
                assert.equal(check.threadId, req.threadId);
                assert.equal(check.leaseId, req.leaseId);
                if (req === held) {
                    assert.equal(check.sessionId, meta.sessionId);
                    assert.equal(check.callId, meta.callId);
                }
            }
        }
        console.log('Native pooled stdio, independent leases, tasks/get and tasks/cancel metadata passed.');
    } finally {
        child.stdin.end();
        const [code] = await exit;
        clearTimeout(limit);
        service.close();
        await rm(home, {recursive: true, force: true});
        assert.equal(code, 0);
    }
}

if (process.argv[2] === '--observe') await observe();
else await integration(...process.argv.slice(2));

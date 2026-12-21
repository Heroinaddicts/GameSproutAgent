"""Check billing keys across native history pages and incremental task claims on cold launches."""
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from http.server import ThreadingHTTPServer
import SessionTaskFixture as tasks
from CheckNativeMemoryIsolation import prepare_driver,assert_private_home
from CheckNativeWindowsCommand import setup
from CheckNativeOutputBatch import Peer,answer,call
from NativeCorrectionTests import guard
from TaskUsageTests import FLASH,OFF,row
from NativeToolsFixture import host_state
from CheckNativeTurnFailure import COUNT,GENERATE

class Provider(Peer):
    def do_POST(self):
        if self.path==GENERATE:
            p=self.server
            ctx=host_state(p.profile,'budget/sessions.json')['agents'][p.actor]['pinnedContext']
            p.keys.append({k:ctx.get(k) for k in ('project_id','session_id','agent_id','task_id','continued_from_turn','explanation_only','output_writable','output_parts','session_work','billing_ticket') if k in ctx})
        super().do_POST()
def trial(n,root,peer,agent,driver,exe):
    root.mkdir()
    cmd,env=prepare_driver(agent, driver,exe,root)
    project,profile,actor=setup(root,peer,retry_limit=1)
    peer.actor,peer.profile=actor,profile
    A='请总结现有项目的目标。'
    why='为什么刚才又停下了？'
    B='请导出报告到 initial.md。'
    records=[]
    historical={}
    def owner():
        session,=[s for s in json.loads((profile/"sessions.json").read_bytes())["sessions"] if s["id"]==actor]
        assert "turnTasks" not in session
        return session

    def stamps(folder):
        # A same-content rewrite still changes an inode or a timestamp.
        rows={}
        with os.scandir(folder) as entries:
            for entry in entries:
                assert entry.name.endswith(".json") and entry.is_file(follow_symlinks=False)
                st=entry.stat()
                rows[entry.name]=(st.st_ino,st.st_mtime_ns,st.st_ctime_ns,st.st_size)
        return rows

    def phase(label,turns,prev,manual=False,publish=False):
        peer.calls=[];peer.keys=[];peer.stage=label;peer.plan=[]
        peer.forwarded_correction=False
        if publish: peer.plan.append([call("create_file","publish",path="@output/initial.md",content="Evidence 49 50 51\n")])
        for i,prompt in enumerate(turns):peer.plan.append(answer(label+str(i),prompt))
        settings=dict(env,AGENT_HISTORY_PROMPTS='|'.join(turns),AGENT_HISTORY_PREVIOUS=str(prev))
        scale={"newdoc":100,"resume":10000,"paged":50000}.get(label) if n==49 else None
        if scale:
            assert len(turns)==1
            session=owner()
            folder=tasks.directory(profile,session)
            count=len(stamps(folder))
            added={"history-"+str(i):tasks.key("task-"+str(i)) for i in range(count,scale)}
            tasks.bind(profile,session,added)
            historical.update(added)
            before=stamps(folder)
            assert len(before)==scale
            settings["AGENT_HISTORY_OLD_TURN"]="history-50"
            size=(profile/"sessions.json").stat().st_size
        if manual:settings['AGENT_HISTORY_PAGE']='1'
        started_ms=time.time_ns()//1000000
        result=subprocess.run(cmd,env=settings,cwd=root,capture_output=True,timeout=150)
        log=result.stdout+result.stderr
        (root/(label+'.log')).write_bytes(log)
        assert_private_home(env)
        status=[json.loads(l[8:]) for l in log.splitlines() if l.startswith(b'HISTORY ')]
        print(n,label,'exit',result.returncode,'usage',len(peer.keys),'users',[r['users'] for r in status[:2]],'more',[r['more'] for r in status[:2]],flush=True)
        assert result.returncode==0 and b"HISTORY-RESULT PASS" in log,log[-1200:].decode(errors='replace')
        assert not peer.plan and not peer.forwarded_correction
        assert [p for p,b in peer.calls]==[COUNT,GENERATE]*(len(turns)+int(publish))
        ack=[r for r in status if r['stage']=='ack']
        assert len(ack)==len(turns)
        if manual:
            assert status[0]['users']==50 and status[0]['more'] and status[1]['stage']=='manual' and status[1]['users']==prev,status
            assert status[0]['latest']==status[1]['latest'] and status[0]['task']==status[1]['task']
        elif prev:assert status[0]['users']==min(prev,50),status
        if scale:
            assert status[0]["oldTask"]==ack[-1]["oldTask"]==historical["history-50"]
            after=stamps(folder)
            assert len(after)==scale+1 and all(after.get(k)==v for k,v in before.items())
            added,=set(after)-set(before)
            assert added==tasks.key(ack[-1]["latest"])+".json"
            claims=tasks.bindings(profile,owner())
            assert all(claims[k]==task for k,task in historical.items())
            assert claims[ack[-1]["latest"]]==ack[-1]["task"]
            new_size=(profile/"sessions.json").stat().st_size
            assert 0<after[added][3]<2048 and max(size,new_size)<16384
            assert ack[-1]["ticks"] and ack[-1]["heartbeat_max_us"]>=ack[-1]["heartbeat_p95_us"]>0
            print("TaskHistory",json.dumps(dict(history=scale,root_before=size,root_after=new_size,
                  appended_bytes=after[added][3],rewritten_claims=0,restore_ms=status[0]["at_ms"]-started_ms,
                  after_launch_ms=status[0]["ms"],
                  heartbeat_max_us=ack[-1]["heartbeat_max_us"],heartbeat_p95_us=ack[-1]["heartbeat_p95_us"])),flush=True)
        keys=peer.keys
        assert [r['task'] for r in ack]==[x['task_id'] for x in keys[-len(ack):]]
        rows=[json.loads(r) for r in (profile/'budget/provider-usage.jsonl').read_bytes().splitlines()]
        assert len(rows)==len(records)+len(keys)
        for ctx,charge in zip(keys,rows[len(records):]):
            assert charge['task']==guard.task_usage.identity(ctx)
            assert (charge['input'],charge['output'])==(300,22)
            assert re.fullmatch('[a-f0-9]{64}',ctx['task_id']) and not ctx.get('session_work') and not ctx.get('billing_ticket')
            records.append(dict(phase=label,ctx=ctx,ledger_key=charge['task'],request=charge['request_id']))
        (root/'bindings.json').write_text(json.dumps(records,ensure_ascii=False,indent=2))
        return keys,ack[-1]['latest']
    seed,_=phase('seed',[A]+[why]*n,0)
    assert len({x['task_id'] for x in seed})==n+1 and all(x.get('explanation_only') for x in seed[1:])
    b,source=phase('newdoc',[B],n+1)
    assert b[0].get('output_writable') and not b[0].get('continued_from_turn') and b[0]['task_id'] not in {x['task_id'] for x in seed},b
    ct,latest=phase('resume',['继续'],n+2)
    assert ct[0]['continued_from_turn']==source,ct
    page,end=phase('paged',['继续'],n+3,True,True)
    assert all(x.get('continued_from_turn')==latest for x in page),page
    assert (project/'Output/initial.md').read_text()=='Evidence 49 50 51\n'
    charged=records[n+1:]
    assert len({r['ledger_key'] for r in charged})==len({r['ctx']['task_id'] for r in charged})==1
    assert len({r['request'] for r in records})==len(records)
    # The local provider is unpriced. Re-run the observed task keys in a
    # separate, real Ledger using the report's deterministic off-peak receipt.
    u=guard.task_usage
    amounts=[]
    for j,r in enumerate(charged):
        key=r['ledger_key']
        ledger=u.Ledger(root/'priced-replay.jsonl')
        if j:
            try:ledger.reserve(key,FLASH,(1,0,-1),False,6000,500,OFF)
            except u.BudgetRejected as exc:assert '任务' in str(exc)
            else:raise AssertionError('task cap reopened')
        token=ledger.reserve(key,FLASH,(4,0,-1),False,6000,500,OFF)
        amounts.append(ledger.finish(token,dict(row(OFF),request_id=r['request']))['cost_nano_cny'])
    assert amounts==[8000000,16000000,24000000,32000000],amounts
    print('PASS',n,'A + questions + B + continue + manually paged continue, original',source,'key',key,'priced replay nano-CNY',amounts)
if __name__=="__main__":
    agent,driver,exe,scratch=[Path(arg).resolve() for arg in sys.argv[1:]]
    scratch.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp, ThreadingHTTPServer(("127.0.0.1",0),Provider) as peer:
        assert peer.server_port not in (8081,8082)
        worker=threading.Thread(target=peer.serve_forever,daemon=True)
        worker.start()
        try:
            for n in (49,50,51):
                trial(n,Path(tmp)/str(n),peer,agent,driver,exe)
        finally:
            peer.shutdown()
            worker.join()

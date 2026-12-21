"""Two independent ToolRunModule processes, one profile, no in-memory restart."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

def digest(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def snapshot(path):
    p = Path(path)
    st = p.stat()
    return dict(sha256=digest(p), size=st.st_size, inode=st.st_ino, dev=st.st_dev,
                mtime_ns=st.st_mtime_ns, ctime_ns=st.st_ctime_ns)


def verify(exe,run):
    data = dict(executable=digest(exe))
    for phase in ('seed','replay'):
        batch = subprocess.run([str(exe),phase,str(run)], cwd=run, capture_output=True,timeout=40)
        (run/(phase+'.stderr')).write_bytes(batch.stderr)
        (run/(phase+'.json')).write_bytes(batch.stdout)
        if batch.stderr: print(batch.stderr.decode(),flush=True)
        batch.check_returncode()
        record = data[phase] = json.loads(batch.stdout)
        assert record['phase']==phase and record['pid']>0 and digest(exe)==data['executable']
        for case in ('N9','D2'):
            row = record[case]
            for key in ('target','receipt'):
                state = row[key+'Stat'] = snapshot(row[key])
                assert state['sha256']==row[key+'Sha256']
            assert row['callbacks']==1 and row['workerJobs']==int(phase=='seed')
            print(phase,record['pid'],case,row['tool'],row['status'],row.get('code'),row['workerJobs'],row['targetSha256'])
        manifest = Path(record['D2']['manifest']).read_bytes()
        (run/('manifest-'+phase+'.json')).write_bytes(manifest)
        ref, = json.loads(manifest)['items']
        assert ref['id']==record['D2']['id'] and ref['sha256']==record['D2']['indexedSha256']
        assert record['D2']['beforePublishCalls']==int(phase=='seed')
        assert (ref['sha256']==record['D2']['receiptSha256'])==(phase=='replay')
        original = (run/'ordinary/before-truncation.json').read_bytes()
        assert json.loads(original)['status']=='completed' and not json.loads(original).get('ticketNumber')
        assert hashlib.sha256(original).hexdigest()==data['seed']['N9']['completedSha256']
        assert Path(record['N9']['receipt']).read_bytes()==original[:23]
    assert data['seed']['pid']!=data['replay']['pid']
    for case in ('N9','D2'):
        left, right = data['seed'][case], data['replay'][case]
        for k in ('call','tool','id','target','receipt','targetStat','receiptStat'):
            assert left[k]==right[k], (case,k,left[k],right[k])
        assert left['ok'] and left['status']=='completed'
    assert data['replay']['N9']['code']=='RECEIPT_UNVERIFIED' and data['replay']['N9']['status']=='unknown'
    assert not data['replay']['N9']['ok'] and data['replay']['D2']['ok']
    assert data['replay']['D2']['status']=='completed'


if __name__=="__main__":
    if not __debug__:
        raise RuntimeError("Receipt assertions require Python without optimization")
    with tempfile.TemporaryDirectory(prefix="cold-receipts-") as root:
        verify(Path(sys.argv[1]).resolve(strict=True),Path(root).resolve(strict=True))

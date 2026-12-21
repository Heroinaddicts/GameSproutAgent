"""Hold the final profile write open while a second offscreen host attempts startup."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unicodedata

from TestPluginFixture import temporary_plugins


def writer_gates(argv, data):
    import fcntl
    import struct
    data.mkdir()
    env=dict(os.environ, QT_QPA_PLATFORM="offscreen",AGENTAPP_DATA_DIR=str(data))
    env.pop("AGENT_EXIT_WRITER",None)
    boot=subprocess.check_output(["/usr/sbin/sysctl","-n","kern.bootsessionuuid"]).strip()
    assert len(boot)==36

    def launch(deny=None):
        result=subprocess.run(argv,env=env,capture_output=True,timeout=8)
        if deny:
            assert result.returncode==1 and deny in result.stderr and "阻止打开资料目录".encode() in result.stderr, result
            assert b"completed one update" not in result.stdout
        else:
            assert result.returncode==0 and b"completed one update" in result.stdout,result

    for stage in ("codex","relay"):
        marker=data/f"client.{stage}.writer"
        with subprocess.Popen(["/bin/sleep","90"],start_new_session=True) as owner:
            try:
                assert os.getsid(owner.pid)==owner.pid
                raw=boot+struct.pack("=i",owner.pid)
                marker.write_bytes(raw)
                # Two new processes must preserve the evidence and never signal
                # a live session learned solely from an untrusted disk record.
                for _ in range(2):
                    launch(stage.encode())
                    assert marker.read_bytes()==raw and owner.poll() is None
            finally:
                if owner.poll() is None:
                    owner.terminate()
                owner.wait(timeout=5)
        launch()
        assert not marker.exists()
        for raw in (boot[:9],boot+struct.pack("=i",0)):
            marker.write_bytes(raw)
            launch(stage.encode())
            assert marker.read_bytes()==raw
            marker.unlink()
        for path,raw in ((marker.with_suffix(".writer.prepare"),boot[:7]),
                         (marker,boot+struct.pack("=i",-0x415050))):
            with path.open("xb") as fd:
                fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
                fd.write(raw)
                fd.flush()
                launch(stage.encode())
                assert path.read_bytes()==raw
            launch()
            assert not path.exists()
        # The preparer has disappeared after fork, but the child has not
        # replaced the reservation with its PID. Only the child holds the lock.
        raw=boot+struct.pack("=i",-0x415050)
        with marker.open("xb") as fd:
            fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
            fd.write(raw)
            fd.flush()
            holder=subprocess.Popen([sys.executable,"-I","-B","-c",
                                     "import os,sys; os.fstat(int(sys.argv[1])); sys.stdin.buffer.read(1)",
                                     str(fd.fileno())],stdin=subprocess.PIPE,pass_fds=(fd.fileno(),),
                                    start_new_session=True)
        try:
            launch(stage.encode())
            assert marker.read_bytes()==raw and holder.poll() is None
        finally:
            holder.stdin.close()
            try:
                holder.wait(timeout=5)
            except subprocess.TimeoutExpired:
                holder.kill()
                holder.wait()
                raise
        assert holder.returncode==0
        launch()
        assert not marker.exists()
        print("Verified live, retired, corrupt, reserved and inherited writer gates",stage,flush=True)


def check(agent, driver, scratch):
    scratch.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix="锁测试-") as temp:
        root = Path(temp).resolve()
        plugins = temporary_plugins(root)
        modules = plugins/"Logic/Module"
        modules.mkdir(parents=True)
        (plugins/"Logic/View").mkdir()
        shutil.copy2(driver,modules)
        shutil.copy2(agent.parent/"Logic/Module"/("ProjectModule"+driver.suffix),modules)
        argv = [agent,"--smoke-test","--plugin-dir="+str(plugins)]
        if sys.platform=="darwin":
            writer_gates(argv,root/"writer-gates")
        for crash in (False,True):
            data = root/("会话-Café-"+str(crash))
            data.mkdir()
            env = dict(os.environ,QT_QPA_PLATFORM="offscreen",AGENTAPP_DATA_DIR=str(data),
                       QT_FORCE_STDERR_LOGGING="1")
            env.pop("AGENT_EXIT_WRITER",None)
            child = subprocess.Popen(argv,env=dict(env,AGENT_EXIT_WRITER="1"),stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic()+12
                while not (data/"releasing").exists():
                    assert child.poll() is None,child.stdout.read()
                    assert time.monotonic()<deadline,"writer never reached shutdown"
                    time.sleep(.02)
                aliases = [data,data.with_name(data.name.lower()),Path(unicodedata.normalize("NFD",str(data)))]
                for spelling in dict.fromkeys(map(str,aliases)):
                    path = Path(spelling)
                    if not path.exists() or not path.samefile(data):
                        continue
                    contender = subprocess.run(argv,env=dict(env,AGENTAPP_DATA_DIR=spelling),
                                               capture_output=True, timeout=6)
                    assert contender.returncode==1 and b"data directory already in use" in contender.stderr,contender
                    assert child.poll() is None and not (data/"last-write").exists()
                if crash:
                    child.kill()
                else:
                    (data/"finish").touch()
                log,_ = child.communicate(timeout=8)
                assert (child.returncode!=0)==crash,log
                if crash:
                    assert not (data/"last-write").exists()
                else:
                    assert (data/"last-write").read_bytes()==b"closed"
                after = subprocess.run(argv,env=env,capture_output=True,timeout=8)
                assert after.returncode==0 and b"completed one update" in after.stdout,after
                print("Profile lock held through", "forced exit" if crash else "last commit",flush=True)
            finally:
                if child.poll() is None:
                    child.kill()
                child.wait(timeout=8)


if __name__=="__main__":
    check(*(Path(value).resolve() for value in sys.argv[1:]))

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
        for crash in (False,True):
            data = root/("会话-Café-"+str(crash))
            data.mkdir()
            env = dict(os.environ,QT_QPA_PLATFORM="offscreen",AGENTAPP_DATA_DIR=str(data))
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

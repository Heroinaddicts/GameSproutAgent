"""Stop the Strata server launched with this checkout's profile inside WSL."""
import argparse
import fcntl
import os
from pathlib import Path
import select
import signal
import sys
import time


def matches(pid, cli, profile):
    try:
        argv = (Path('/proc') / str(pid) / 'cmdline').read_bytes().split(b'\0')
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return False
    expected = [b'serve', b'--offline', b'--profile', os.fsencode(profile),
                b'--host', b'127.0.0.1', b'--port', b'8081', b'--parallel', b'1']
    return argv[1:2] == [os.fsencode(cli)] and argv[2:-1] == expected


def lock_free(path):
    try:
        with path.open('rb') as handle:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except FileNotFoundError:
        pass
    except BlockingIOError:
        return False
    return True


def stop(cli, profile, lock, check_only, require_running=False):
    targets = [int(p.name) for p in Path('/proc').iterdir()
               if p.name.isdigit() and matches(p.name, cli, profile)]
    if require_running:
        return 0 if len(targets) == 1 and not lock_free(lock) else 1
    if not targets and lock_free(lock):
        print('此项目的 Qwen 服务已停止。')
        return 0
    if len(targets) != 1:
        print('无法唯一识别此项目的服务进程；请稍后重试。', file=sys.stderr)
        return 1
    pid = targets[0]
    if check_only:
        print(f'已识别此项目的 Qwen 服务，PID {pid}；本次仅检查。')
        return 0
    try:
        fd = os.pidfd_open(pid)
    except ProcessLookupError:
        fd = None
    if fd is not None:
        try:
            if matches(pid, cli, profile):
                print(f'正在停止 Qwen 服务（PID {pid}）……', flush=True)
                signal.pidfd_send_signal(fd, signal.SIGTERM)
                poller = select.poll()
                poller.register(fd, select.POLLIN)
                if not poller.poll(90_000):
                    print('服务尚未退出，请检查 runtime/strata 下的日志。', file=sys.stderr)
                    return 1
        except ProcessLookupError:
            pass
        finally:
            os.close(fd)
    for _ in range(50):
        if lock_free(lock):
            print('Qwen 服务已停止，启动锁已释放。')
            return 0
        time.sleep(0.1)
    print('启动锁仍被占用，请检查是否有其他启动操作。', file=sys.stderr)
    return 1


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--require-running', action='store_true')
    args = parser.parse_args()
    project = Path(__file__).resolve().parents[1]
    sys.exit(stop(Path('/root/.local/share/strata/terminal/0.1.72/strata.py'),
                  project / 'runtime/strata/qwen-local.json',
                  Path('/run/lock/localagent-strata-8081.lock'), args.check, args.require_running))

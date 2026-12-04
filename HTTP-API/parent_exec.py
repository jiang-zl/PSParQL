"""A child launcher follows the daemon process, across the lifetime of HTTP threads."""
import fcntl
import os
import signal
import subprocess
import sys
import time


def supervise(parent, lockname, command):
    stopping = False
    def stop(*_):
        nonlocal stopping
        stopping = True
    signal.signal(signal.SIGTERM, stop)
    if lockname != "-":
        # A recovering daemon waits here until its predecessor's MPI group has exited.
        lock = open(lockname, "a")
        while not stopping and os.getppid() == parent:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                time.sleep(0.1)
    if stopping or os.getppid() != parent:
        return 1
    child = subprocess.Popen(command, start_new_session=True)
    try:
        while not stopping and os.getppid() == parent:
            try:
                return child.wait(timeout=0.2)
            except subprocess.TimeoutExpired:
                pass
    finally:
        if child.poll() is None:
            try:
                os.killpg(child.pid, signal.SIGTERM)
                child.wait(timeout=2)
            except ProcessLookupError:
                pass
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                child.wait()
    return 1


def guarded(argv, lockname="-"):
    return [sys.executable, os.path.abspath(__file__), str(os.getpid()), str(lockname), *argv]


if __name__ == "__main__":
    sys.exit(supervise(int(sys.argv[1]), sys.argv[2], sys.argv[3:]))

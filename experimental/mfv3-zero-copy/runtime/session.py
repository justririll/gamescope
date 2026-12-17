"""One fixed root-owned daemon per local game. The control socket takes no commands."""
import fcntl
import hashlib
import os
from pathlib import Path
import socket
import struct
import subprocess
import time

ROOT = Path('/usr/local/libexec/gamescope-npufg')
STATS = Path('/sys/class/misc/open-cdsp/stats')
UID = int(os.environ['CLIENT_UID'])
MODEL = Path(os.environ['MODEL_DIR'])


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def systemctl(*args):
    return subprocess.run(['/usr/bin/systemctl', *args], check=True)


def active(*units):
    return subprocess.run(['/usr/bin/systemctl', 'is-active', '--quiet', *units]).returncode == 0


def ready():
    stats = dict(pair.split('=') for pair in STATS.read_text().split())
    require(all(stats.get(k) == '0' for k in ('clients', 'mem_mb', 'mailbox_fault')), 'OpenCDSP busy or quarantined')
    require(Path('/sys/module/open_cdsp/srcversion').read_text().strip() == os.environ['DRIVER_ID'], 'driver mismatch')
    require(Path('/sys/module/open_cdsp/refcnt').read_text().strip() == '0', 'driver in use')
    remote = Path('/sys/class/remoteproc/remoteproc1')
    require((remote / 'firmware').read_text().strip() == 'qcom/x1e80100/gavno-render.mbn'
            and (remote / 'state').read_text().strip() == 'running', 'firmware mismatch')
    require(active('gavno-render.service') and not active('npufgd.service', 'cdsprpcd.service', 'llama-npu.service'), 'other owner')


def run(control):
    _, uid, _ = struct.unpack('3i', control.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    require(uid == UID and uid > 0, 'wrong client')
    locks = []
    for path in ('/run/lock/dot-exclusive-mfnet-true-setup.lock', '/run/open-cdsp-ctl.lock'):
        lock = os.open(path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        locks.append(lock)
    for name in ('weights', 'stages'):
        file = MODEL / (name + '.bin')
        require(not file.is_symlink() and file.stat().st_uid == 0 and not file.stat().st_mode & 0o022, 'unsafe model')
        require(hashlib.sha256(file.read_bytes()).hexdigest() == os.environ[name.upper() + '_SHA256'], 'model mismatch')
    ready()
    restore = active('npufgd.socket')
    child = None
    if restore:
        systemctl('stop', 'npufgd.socket')
    try:
        ready()
        child = subprocess.Popen([ROOT / 'npufgd-zc', MODEL], stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE, env={'NPUFG_ZC_EXPERIMENT': '1', 'NPUFG_ZC_CLIENT_UID': str(uid)})
        require(child.stdout.readline().startswith(b'npufgd-zc: ready @npufg-npu-zc-v1 '), 'daemon startup failed')
        control.sendall(b'READY\n')
        # The launcher closes this descriptor when the game exits, including failed launches.
        control.recv(1)
    finally:
        if child is not None:
            if child.poll() is None:
                child.terminate()
            result = child.wait()
            print('MFNet daemon exit', result, flush=True)
            time.sleep(20)
        if restore and 'mailbox_fault=0' in STATS.read_text().split() and (child is None or child.returncode != 3):
            systemctl('start', 'npufgd.socket')


if __name__ == '__main__':
    with socket.socket(fileno=0) as connection:
        run(connection)

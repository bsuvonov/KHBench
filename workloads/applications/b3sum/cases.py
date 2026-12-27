"""Time stock b3sum on a fresh or reused sparse ext4 image."""
import argparse
from pathlib import Path as P
import hashlib
import json
import os
import resource
import statistics as st
import subprocess as sp
import tempfile
import time

import identity

ROOT = P(__file__).resolve().parent
BIN = 'b3sum'
APPS = ['publish', 'repeat', 'disk', 'build']

def env():
    return dict(HOME=str(D/'home'),LC_ALL='C',TZ='UTC',PATH='/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin',
                PYTHONDONTWRITEBYTECODE='1')

def one(case):
    with tempfile.TemporaryDirectory(prefix=ROOT.name+'-',dir='/dev/shm') as work:
        img=IMAGE if case=='disk' else P(work)/IMAGE.name
        if case=='build':
            sp.run(['truncate','-s','256M',img],env=env(),check=True)
            sp.run(['/usr/sbin/mkfs.ext4','-q','-F','-d',D/'rootfs',img],env=env(),check=True)
        elif case!='disk':
            sp.run(['cp',IMAGE,img],check=True,env=env())
        if case=='repeat':
            previous=sp.check_output([BIN,img.name],cwd=img.parent,env=env(),timeout=90)
            assert previous==(D/'manifest').read_bytes()
        stat=img.stat()
        before=resource.getrusage(resource.RUSAGE_CHILDREN)
        start=time.monotonic_ns()
        command=[BIN,img.name]
        result=sp.run(command,cwd=img.parent,env=env(),capture_output=True,timeout=90,check=True)
        finish=time.monotonic_ns()
        after=resource.getrusage(resource.RUSAGE_CHILDREN)
        assert not result.stderr
        if case=='build':
            expected=sp.check_output([BIN,'--no-mmap',img.name],cwd=img.parent,env=env(),timeout=90)
            assert result.stdout==expected
            sp.run(['/usr/sbin/e2fsck','-fn',img],capture_output=True,check=True)
        else:
            assert result.stdout==(D/'manifest').read_bytes()
        assert stat.st_size == img.stat().st_size == 256 * 1024 * 1024
        if case != 'disk':
            assert img.stat().st_blocks * 512 == stat.st_size, 'tmpfs image did not fully populate'
        if case in ('publish','build'):
            if stat.st_blocks * 512 >= stat.st_size:
                raise ValueError('expected a sparse tmpfs image, check the fixture and cp implementation')
        return dict(name=case,wall_ns=finish-start,
            cpu_ns=round(1e9*(after.ru_utime+after.ru_stime-before.ru_utime-before.ru_stime)),
            sys_ns=round(1e9*(after.ru_stime-before.ru_stime)),minor=after.ru_minflt-before.ru_minflt,
            major=after.ru_majflt-before.ru_majflt,input=after.ru_inblock-before.ru_inblock,
            bytes=stat.st_size,start_blocks=stat.st_blocks,end_blocks=img.stat().st_blocks,
            sha256=hashlib.sha256(result.stdout).hexdigest(),digest=result.stdout.decode().split()[0])

def main():
    global D, IMAGE
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('fixture', type=P, help='directory created by prepare.sh')
    parser.add_argument('output', type=P, help='new results directory')
    parser.add_argument('--case', choices=APPS, action='append')
    args = parser.parse_args()
    if os.geteuid() == 0 or not __debug__:
        parser.error('run as a regular user with assertions enabled')
    D = args.fixture.resolve(strict=True)
    IMAGE = D / 'rootfs.img'
    out = args.output.resolve()
    if args.case and len(args.case) != len(set(args.case)):
        parser.error('each case may be selected once')
    out.mkdir()
    sp.run(['sha256sum','-c','--quiet','inputs.sha256'],cwd=D,env=env(),check=True)
    if sp.check_output(['findmnt','-n','-o','FSTYPE','-T','/dev/shm'],env=env()).strip() != b'tmpfs':
        parser.error('expected a tmpfs at /dev/shm')
    version=sp.check_output([BIN,'--version'],env=env(),text=True).strip()
    print(version,flush=True)
    if version != 'b3sum 1.2.0':
        parser.error('the original workload requires b3sum 1.2.0')
    (out/'version').write_text(version+'\n')
    (out/'bootid').write_text(P('/proc/sys/kernel/random/boot_id').read_text())
    (out/'build-id').write_text(identity.build_id()+'\n')
    rows=[]
    for k in (args.case or APPS):
        batch=[one(k) for _ in range(9)]
        rows.extend(batch)
        (out/'timed.json').write_text(json.dumps(rows, indent=2)+'\n')
        wall = st.median(r['wall_ns'] for r in batch[2:])/1e6
        cpu = st.median(r['cpu_ns'] for r in batch[2:])/1e6
        print(f'{k}  {wall:.3f} ms elapsed  {cpu:.3f} ms CPU',flush=True)
if __name__ == '__main__':
    main()


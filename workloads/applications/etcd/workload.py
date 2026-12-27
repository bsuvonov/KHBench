"""Single-member etcd workload with normal storage settings and periodic MVCC compaction."""
import base64
from bisect import bisect_right
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
import ctypes
import http.client
import json
import mmap
import os
from pathlib import Path
import random
import select
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from typing import NamedTuple
import urllib.error
import urllib.request

ROOT=Path.cwd()
OUT=ROOT/"results"
SCRATCH=ROOT/"scratch"
CG=Path("/sys/fs/cgroup")/(ROOT.name+"-etcd")
KEYS=2048
WORKERS=4
RATE=40
PREFIXES=("/registry/pods/","/registry/configmaps/","/registry/leases/")

def wire(value):
    return base64.b64encode(value).decode()

def key(i):
    return f"{PREFIXES[i%3]}ns-{i%32:02d}/item-{i:04d}".encode()

def value(i,version):
    kind=("Pod","ConfigMap","Lease")[i%3]
    obj={"apiVersion":("v1" if kind!="Lease" else "coordination.k8s.io/v1"),
         "kind":kind,"metadata":{"name":f"item-{i:04d}","namespace":f"ns-{i%32:02d}","generation":version}}
    if kind=="Pod":
        obj["spec"]={"containers":[{"name":"worker","image":"example.invalid/worker:1","env":[
            {"name":f"SETTING_{j}","value":f"value-{i}-{j}-{version}"} for j in range(36)]}]}
        obj["status"]={"phase":"Running","podIP":f"10.0.{i//256}.{i%256}"}
    elif kind=="ConfigMap":
        obj["data"]={f"option-{j:02d}":f"config-{i}-{version}-"+("a"*128) for j in range(18)}
    else:
        obj["spec"]={"holderIdentity":f"controller-{i}","leaseDurationSeconds":30,"leaseTransitions":version}
    return json.dumps(obj,separators=(",",":")).encode()

def point(i):
    return {"key":wire(key(i))}

def put(i,version):
    return {**point(i),"value":wire(value(i,version))}

def verify(row):
    k=base64.b64decode(row["key"])
    i=int(k.rsplit(b"-",1)[1])
    assert 0<=i<KEYS and k==key(i)
    v=base64.b64decode(row["value"])
    generation=json.loads(v)["metadata"]["generation"]
    assert v==value(i,generation)
    return i,generation

def verify_range(result, expected_keys):
    """Check complete membership against the immutable set of seeded keys."""
    assert not result.get("more", False), "unexpected partial range response"
    rows = result.get("kvs", [])
    assert len(rows) == len(expected_keys) == int(result["count"]), "incomplete range"
    items = []
    for row in rows:
        i, generation = verify(row)
        items.append((i, generation, int(row["mod_revision"])))
    assert {i for i, _, _ in items} == set(expected_keys), "wrong range membership"
    return items


class Write(NamedTuple):
    key: int
    generation: int
    revision: int
    started_ns: int
    acknowledged_ns: int


class Read(NamedTuple):
    started_ns: int
    completed_ns: int
    revision: int
    items: list


def verify_read_revisions(seed_revisions, writes, reads):
    """Check payload generations at each linearizable read's snapshot revision."""
    checkpoint = max(seed_revisions.values())
    histories = {i: [(revision, 2)] for i, revision in seed_revisions.items()}
    previous_revision = checkpoint
    for write in sorted(writes, key=lambda item: item.revision):
        assert write.revision > previous_revision, "duplicate or invalid write revision"
        histories[write.key].append((write.revision, write.generation))
        previous_revision = write.revision

    # A read cannot include any write that started after the read returned.
    # The first such write in revision order bounds the whole snapshot.
    pending = iter(sorted(writes, key=lambda item: item.started_ns, reverse=True))
    write = next(pending, None)
    revision_ceiling = previous_revision
    for read in sorted(reads, key=lambda item: item.completed_ns, reverse=True):
        while write is not None and write.started_ns > read.completed_ns:
            revision_ceiling = min(revision_ceiling, write.revision - 1)
            write = next(pending, None)
        assert read.revision <= revision_ceiling, "range header includes a future write"

    acknowledged = iter(sorted(writes, key=lambda item: item.acknowledged_ns))
    completed = iter(sorted(reads, key=lambda item: item.completed_ns))
    write = next(acknowledged, None)
    earlier_read = next(completed, None)
    revision_floor = checkpoint
    read_floor = checkpoint
    for read in sorted(reads, key=lambda item: item.started_ns):
        while write is not None and write.acknowledged_ns <= read.started_ns:
            revision_floor = max(revision_floor, write.revision)
            write = next(acknowledged, None)
        assert revision_floor <= read.revision <= previous_revision, "stale or invalid range header"
        while earlier_read is not None and earlier_read.completed_ns <= read.started_ns:
            read_floor = max(read_floor, earlier_read.revision)
            earlier_read = next(completed, None)
        assert read.revision >= read_floor, "range header regressed after a completed read"
        for i, generation, mod_revision in read.items:
            history = histories[i]
            position = bisect_right(history, (read.revision + 1,)) - 1
            assert position >= 0
            assert history[position] == (mod_revision, generation), "stale range value"


class Client:
    def __init__(self,port):
        self.connection=http.client.HTTPConnection("127.0.0.1",port,timeout=30)

    def call(self,method,data,compacted=False):
        self.connection.request("POST","/v3/"+method,json.dumps(data,separators=(",",":")),
                                {"Content-Type":"application/json"})
        response=self.connection.getresponse()
        payload=json.loads(response.read())
        if compacted:
            assert response.status>=400 and "compacted" in payload.get("message",payload.get("error","")),payload
        else:
            assert response.status==200 and "error" not in payload,(method,response.status,payload)
        return payload

    def close(self):
        self.connection.close()

def counters(path):
    return {k:int(v) for k,v in (line.split() for line in path.read_text().splitlines())}

def stat(pid):
    fields=Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].split()
    return dict(zip(("minor","major"),[int(fields[7]),int(fields[9])]))

def measure(pid,cg):
    io={k.rstrip(":"):int(v) for k,v in
        (line.split() for line in Path(f"/proc/{pid}/io").read_text().splitlines())}
    cpu=counters(cg/"cpu.stat")
    mem=counters(cg/"memory.stat")
    return dict(**stat(pid),read_bytes=io["read_bytes"],write_bytes=io["write_bytes"],
                user_usec=cpu["user_usec"],system_usec=cpu["system_usec"],
                pgmajfault=mem["pgmajfault"],workingset_refault_file=mem["workingset_refault_file"])

def difference(before,after):
    return {key:after[key]-v for key,v in before.items()}

def snapshot(pid,file,out,name):
    size=file.stat().st_size
    page=os.sysconf("SC_PAGESIZE")
    vec=(ctypes.c_ubyte*((size+page-1)//page))()
    with file.open("rb") as f,mmap.mmap(f.fileno(),size,access=mmap.ACCESS_COPY) as area:
        address=ctypes.addressof(ctypes.c_ubyte.from_buffer(area))
        libc=ctypes.CDLL(None,use_errno=True)
        if libc.mincore(ctypes.c_void_p(address),ctypes.c_size_t(size),vec):
            raise OSError(ctypes.get_errno(),"mincore")
    resident=bytes(v&1 for v in vec)
    ptes=bytearray(len(vec))
    with Path(f"/proc/{pid}/pagemap").open("rb",buffering=0) as f:
        for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
            fields=line.split(None,5)
            if len(fields)!=6 or fields[5]!=str(file):
                continue
            start,end=(int(x,16) for x in fields[0].split("-"))
            base=int(fields[2],16)//page
            n=min((end-start)//page,len(vec)-base)
            if n>0:
                f.seek(start//page*8)
                entries=f.read(n*8)
                assert len(entries)==n*8
                for i in range(n):
                    ptes[base+i]|=entries[i*8+7]>>7
    (out/f"{name}.residency").write_bytes(resident)
    (out/f"{name}.ptes").write_bytes(ptes)
    return dict(label=name,ts_ns=time.monotonic_ns(),bytes=size,pages=len(vec),cached=sum(resident),pte_pages=sum(ptes),
                mixed_windows=sum(0<sum(resident[i:i+16])<16 for i in range(0,len(vec)-15,16)))

def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1",0))
        return sock.getsockname()[1]

def compact(port,revision,bin_dir):
    command=[str(bin_dir/"etcdctl"),f"--endpoints=http://127.0.0.1:{port}",
             "--command-timeout=60s","compact","--physical",str(revision)]
    start=time.monotonic_ns()
    r=subprocess.run(command,check=True,capture_output=True,text=True,timeout=65)
    elapsed=time.monotonic_ns()-start
    assert r.stdout.strip()==f"compacted revision {revision}",r.stdout
    return dict(revision=revision,elapsed_ns=elapsed,stdout=r.stdout.strip())

def seed(client):
    # Build an initial store with three ordinary revisions of every object.
    revisions = {}
    for version in range(3):
        for start in range(0,KEYS,64):
            r=client.call("kv/txn",{"success":[{"request_put":put(i,version)} for i in range(start,start+64)]})
            assert r["succeeded"] and len(r["responses"])==64
            if version==2:
                revision=int(r["header"]["revision"])
                for i in range(start,start+64):
                    revisions[i]=revision
    return revisions

def percentile(data,fraction):
    return sorted(data)[min(len(data)-1,int(fraction*len(data)))]/1e6

def request_statistics(latencies, before_ns=None):
    stats = {}
    for operation, samples in latencies.items():
        values = [duration for begin, duration in samples if before_ns is None or begin < before_ns]
        stats[operation] = dict(count=len(values),
                                p50_ms=percentile(values,.50) if values else None,
                                p99_ms=percentile(values,.99) if values else None)
    return stats

def trial(phase,interval,after,diagnostic,policy=None,*,bin_dir=None,out_dir=None,data_dir=None,
          fixed_ordinary_work=False):
    out=out_dir if out_dir is not None else OUT/phase
    out.mkdir()
    data=data_dir if data_dir is not None else SCRATCH/phase
    bin_dir=bin_dir if bin_dir is not None else ROOT/"bin"
    cg=CG
    cg.mkdir()
    def place():
        (cg/"cgroup.procs").write_text(str(os.getpid()))
    etcd=observer=selector=None
    try:
        assert (cg/"memory.max").read_text().strip()=="max"
        assert (cg/"memory.high").read_text().strip()=="max"
        port,peer=free_port(),free_port()
        while port==peer:
            peer=free_port()
        client_url=f"http://127.0.0.1:{port}"
        peer_url=f"http://127.0.0.1:{peer}"
        argv=[str(bin_dir/"etcd"),"--name","default","--data-dir",str(data),
              "--listen-client-urls",client_url,"--advertise-client-urls",client_url,
              "--listen-peer-urls",peer_url,"--initial-advertise-peer-urls",peer_url,
              "--initial-cluster",f"default={peer_url}"]
        with (out/"server.log").open("w") as log:
            etcd=subprocess.Popen(argv,stdout=log,stderr=log,preexec_fn=place)
        for _ in range(200):
            if etcd.poll() is not None:
                raise RuntimeError("etcd exited before readiness")
            try:
                with urllib.request.urlopen(client_url+"/health",timeout=1) as response:
                    if json.load(response).get("health")=="true":
                        break
            except (OSError,urllib.error.URLError):
                pass
            time.sleep(.1)
        else:
            raise RuntimeError("etcd readiness timed out")
        client=Client(port)
        seed_revisions=seed(client)
        checkpoint=max(seed_revisions.values())
        namespace_keys=defaultdict(list)
        for i in range(KEYS):
            namespace_keys[i%3,i%32].append(i)
        db=data/"member/snap/db"
        (out/"backend.maps").write_text("\n".join(l for l in Path(f"/proc/{etcd.pid}/maps").read_text().splitlines() if str(db) in l)+"\n")
        for section in Path(f"/proc/{etcd.pid}/smaps").read_text().split("VmFlags:"):
            if str(db) in section:
                index=Path(f"/proc/{etcd.pid}/smaps").read_text().find(str(db))
                (out/"backend.smaps").write_text(Path(f"/proc/{etcd.pid}/smaps").read_text()[index:].split("VmFlags:",1)[0])
                break
        if policy:
            with (out/"selector.log").open("w") as log:
                selector=subprocess.Popen([str(ROOT/"selector"),str(etcd.pid),str(db.stat().st_ino),
                                           policy,str(int(diagnostic))],stdin=subprocess.PIPE,
                                          stdout=subprocess.PIPE,stderr=log,text=True)
            ready,_,_=select.select([selector.stdout],[],[],15)
            assert ready and selector.stdout.readline().strip()=="ready","selector failed to attach"
        if diagnostic:
            with (out/"observer.log").open("w") as log:
                observer=subprocess.Popen([str(ROOT/"observe"),str(cg.stat().st_ino),
                                           str(out/"faults.bin"),str(db.stat().st_ino)],
                                          stdout=subprocess.PIPE,stderr=log,text=True)
            ready,_,_=select.select([observer.stdout],[],[],15)
            assert ready and observer.stdout.readline().strip()=="ready","observer failed to attach"
        samples=[]
        if diagnostic:
            samples.append(snapshot(etcd.pid,db,out,"begin"))
        initial=measure(etcd.pid,cg)
        start=time.monotonic()+.25
        count=(interval+after)*RATE
        ordinary_steps=interval*RATE
        halted=threading.Event()
        phase_release_ns = None

        def record_release():
            nonlocal phase_release_ns
            phase_release_ns = time.monotonic_ns()

        phase_boundary = threading.Barrier(WORKERS + 1, action=record_release) if fixed_ordinary_work else None
        def worker(lane):
            api=Client(port)
            rng=random.Random(42+lane)
            observed=defaultdict(list)
            writes=[]
            reads=[]
            origin=start
            first_step=0
            try:
                for step in range(count):
                    if halted.is_set():
                        break
                    if phase_boundary is not None and step == ordinary_steps:
                        # Finish the ordinary workload, then wait for the CPU snapshot.
                        phase_boundary.wait()
                        phase_boundary.wait()
                        origin=phase_release_ns/1e9
                        first_step=ordinary_steps
                    deadline=origin+(step-first_step)/RATE
                    remaining=deadline-time.monotonic()
                    if remaining>0:
                        halted.wait(remaining)
                    if halted.is_set():
                        break
                    operation=rng.randrange(100)
                    # Writes use disjoint keys. Reads span all namespaces.
                    if operation<20:
                        i=lane+WORKERS*rng.randrange(KEYS//WORKERS)
                        version=3+step
                        args=put(i,version)
                        name="update"
                        method="kv/put"
                    elif operation<25:
                        namespace=rng.randrange(32)
                        kind=rng.randrange(3)
                        prefix=f"{PREFIXES[kind]}ns-{namespace:02d}/".encode()
                        args={"key":wire(prefix),"range_end":wire(prefix[:-1]+b"0")}
                        name="list"
                        method="kv/range"
                    else:
                        i=rng.randrange(KEYS)
                        args=point(i)
                        name="get"
                        method="kv/range"
                    begin=time.monotonic_ns()
                    result=api.call(method,args)
                    end=time.monotonic_ns()
                    revision=int(result["header"]["revision"])
                    if method=="kv/range":
                        keys=(i,) if name=="get" else namespace_keys[kind,namespace]
                        reads.append(Read(begin,end,revision,verify_range(result,keys)))
                    else:
                        writes.append(Write(i,version,revision,begin,end))
                    observed[name].append((begin,end-begin))
            except BaseException:
                halted.set()
                if phase_boundary is not None:
                    phase_boundary.abort()
                raise
            finally:
                api.close()
            return observed,writes,reads
        compactions=[]
        with ThreadPoolExecutor(max_workers=WORKERS) as pool:
            futures=[pool.submit(worker,lane) for lane in range(WORKERS)]
            try:
                for t in range(30,interval+1,30) if diagnostic else (interval,):
                    if halted.wait(max(0,start+t-time.monotonic())):
                        break
                    if diagnostic:
                        samples.append(snapshot(etcd.pid,db,out,f"sec-{t}"))
                assert not halted.is_set(),"client workload failed before scheduled compaction"
                if time.monotonic()<start+interval:
                    assert not halted.wait(start+interval-time.monotonic())
                if phase_boundary is not None:
                    phase_boundary.wait()
                precompact=measure(etcd.pid,cg)
                mark=time.monotonic_ns()
                if phase_boundary is not None:
                    phase_boundary.wait()
                cp=compact(port,checkpoint,bin_dir)
                cp.update(start_ns=mark,end_ns=time.monotonic_ns())
                compactions.append(cp)
                if diagnostic:
                    samples.append(snapshot(etcd.pid,db,out,"post-compact"))
                completed=[f.result() for f in futures]
            finally:
                halted.set()
                if phase_boundary is not None:
                    phase_boundary.abort()
        end=time.monotonic()
        final=measure(etcd.pid,cg)
        if observer:
            observer.send_signal(signal.SIGINT)
            assert observer.wait(timeout=20)==0
            observer=None
        elif diagnostic:
            raise RuntimeError("missing observer")
        if selector:
            evidence,_=selector.communicate(input="",timeout=20)
            assert selector.returncode==0,"selector failed during trial"
            (out/"selector.json").write_text(evidence)
        # Verify that old revisions were deleted and the current store matches
        # the deterministic final writes from all workers.
        client.call("kv/range",{**point(0),"revision":str(checkpoint-1)},compacted=True)
        live={}
        for prefix in PREFIXES:
            rows=client.call("kv/range",{"key":wire(prefix.encode()),
                                        "range_end":wire(prefix[:-1].encode()+b"0")})
            for row in rows["kvs"]:
                i,version=verify(row)
                assert i not in live
                live[i]=version
        expected=dict.fromkeys(range(KEYS),2)
        latencies=defaultdict(list)
        writes=[]
        reads=[]
        for ops,worker_writes,worker_reads in completed:
            writes.extend(worker_writes)
            reads.extend(worker_reads)
            for name,values in ops.items():
                latencies[name].extend(values)
        verify_read_revisions(seed_revisions,writes,reads)
        for write in sorted(writes,key=lambda item: item.revision):
            expected[write.key]=write.generation
        assert live==expected
        total=sum(map(len,latencies.values()))
        assert total==WORKERS*count
        client.close()
        (out/"requests.json").write_text(json.dumps(latencies,separators=(",",":"))+"\n")
        ordinary = dict(stats=request_statistics(latencies, mark), delta=difference(initial, precompact))
        if fixed_ordinary_work:
            ordinary["completed"] = sum(begin + duration <= mark for values in latencies.values()
                                        for begin, duration in values)
            assert ordinary["completed"] == sum(op["count"] for op in ordinary["stats"].values()) == (
                WORKERS * interval * RATE)
            ordinary["phase_boundary_delay_ns"] = phase_release_ns - round((start + interval) * 1e9)
            assert ordinary["phase_boundary_delay_ns"] >= 0

        result=dict(phase=phase,scored=not diagnostic,argv=argv,db_inode=db.stat().st_ino,
                    policy=policy or "native",start_ns=round(start*1e9),end_ns=round(end*1e9),
                    interval_s=interval,after_s=after,operations=total,measured_s=end-start,
                    ops_per_s=total/(end-start),stats=request_statistics(latencies),
                    ordinary=ordinary,
                    cp=compactions,delta=difference(initial,final),retained_keys=len(live),
                    obsolete_revision_verified=True,read_revisions_verified=len(reads),pid=etcd.pid,
                    db_bytes=db.stat().st_size,
                    memory_max=(cg/"memory.max").read_text().strip(),
                    memory_high=(cg/"memory.high").read_text().strip(),
                    memory_events=counters(cg/"memory.events"),residency=samples)
        (out/"result.json").write_text(json.dumps(result,indent=2)+"\n")
        if out_dir is None:
            print(phase,result["operations"],result["db_bytes"],result["delta"],flush=True)
        return result
    finally:
        if selector and selector.poll() is None:
            try:
                selector.communicate(input="",timeout=20)
            except subprocess.TimeoutExpired:
                selector.kill()
                selector.communicate()
        if observer and observer.poll() is None:
            observer.send_signal(signal.SIGINT)
            observer.wait(timeout=20)
        if etcd and etcd.poll() is None:
            etcd.terminate()
            try:
                etcd.wait(timeout=20)
            except subprocess.TimeoutExpired:
                etcd.kill()
                etcd.wait()
        assert not (cg/"cgroup.procs").read_text().strip()
        cg.rmdir()

def main():
    smoke="--smoke" in sys.argv
    interval,after=(3,2) if smoke else (300,10)
    SCRATCH.mkdir()
    try:
        trial("timed",interval,after,False)
        trial("diagnostic",interval,after,True)
    finally:
        shutil.rmtree(SCRATCH)

if __name__=="__main__":
    main()


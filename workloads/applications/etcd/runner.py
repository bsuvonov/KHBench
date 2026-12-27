#!/usr/bin/python3
"""HeurBench driver for the pinned etcd release."""
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import sys
import tarfile
from tempfile import TemporaryDirectory
from urllib.request import urlopen

import etcd_workload as workload


VERSION = "3.7.5"
ASSET = f"etcd-v{VERSION}-linux-amd64"
RELEASE_SHA256 = "c94423a71b2fd7ce4f291968ae7d7bc76194ee16b99d2d8a83001f25f64712b4"
BINARIES = {
    "etcd": "8820a9eb86c3de04cb302bf652832af606f6188446fd70013d42479b17c13f6d",
    "etcdctl": "d32c86658123a1e32b15fc110b31d1a362b8f990dad11458c99491ae40cb50f0",
}


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def installed(directory):
    return all(os.access(directory / name, os.X_OK) and digest(directory / name) == expected
               for name, expected in BINARIES.items())


def fetch(build):
    if platform.machine() != "x86_64":
        raise SystemExit("the pinned etcd release requires x86-64")
    directory = build / "etcd-release"
    if installed(directory):
        return
    with TemporaryDirectory(dir=build) as tmp:
        tmp = Path(tmp)
        archive = tmp / "release.tar.gz"
        url = f"https://github.com/etcd-io/etcd/releases/download/v{VERSION}/{ASSET}.tar.gz"
        with urlopen(url, timeout=60) as response, archive.open("wb") as output:
            shutil.copyfileobj(response, output)
        if digest(archive) != RELEASE_SHA256:
            raise SystemExit("etcd release checksum mismatch")
        with tarfile.open(archive) as release:
            for name, expected in BINARIES.items():
                path = tmp / name
                with release.extractfile(f"{ASSET}/{name}") as source, path.open("wb") as output:
                    shutil.copyfileobj(source, output)
                if digest(path) != expected:
                    raise SystemExit(f"etcd binary checksum mismatch for {name}")
                path.chmod(0o755)
        directory.mkdir(exist_ok=True)
        for name in BINARIES:
            (tmp / name).replace(directory / name)


def describe(plan):
    interval, after = plan["interval_s"], plan["after_s"]
    if type(interval) is not int or not 1 <= interval <= 3600:
        raise SystemExit("interval_s must be an integer from 1 to 3600")
    if type(after) is not int or not 1 <= after <= 3600:
        raise SystemExit("after_s must be an integer from 1 to 3600")
    directory = Path(plan["build_directory"]) / "etcd-release"
    cgroup = workload.CG.parent
    rate = workload.WORKERS * workload.RATE
    operations = (interval + after) * rate
    # Budget 2 KiB per scheduled request for database and WAL growth,
    # with a floor for the seeded store and initial WAL allocation.
    scratch = max(256 << 20, operations * 2048)
    plan = dict(operation="etcd", interval_s=interval, after_s=after,
                operations=operations, ordinary_operations=interval * rate,
                version=VERSION, keys=workload.KEYS, rate=rate,
                bin_dir=str(directory), binary_sha256=BINARIES, scratch_bytes=scratch,
                memory_bytes=256 << 20, requires_block_scratch=True,
                environment=dict(PATH="/usr/bin:/bin", LANG="C", TZ="UTC", PYTHONDONTWRITEBYTECODE="1"))
    if platform.machine() != "x86_64":
        plan["unavailable"] = "the pinned etcd release requires x86-64"
    elif not installed(directory):
        plan["unavailable"] = "pinned etcd binaries are missing or do not match; run make etcd"
    elif not os.access(cgroup, os.W_OK) or not (cgroup / "cgroup.subtree_control").is_file():
        plan["unavailable"] = "etcd needs a writable cgroup v2 root"
    elif not {"cpu", "memory"} <= set((cgroup / "cgroup.subtree_control").read_text().split()):
        plan["unavailable"] = "etcd needs the cpu and memory cgroup v2 controllers"
    return plan


def timed(plan, output):
    def interrupt(signum, frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, interrupt)
    index = plan["repetition"]
    out = Path(output).with_name(f"etcd-{index}")
    result = workload.trial(
        f"native-{index}", plan["interval_s"], plan["after_s"], False,
        bin_dir=Path(plan["bin_dir"]), out_dir=out, data_dir=Path(os.environ["HOME"]) / "store",
        fixed_ordinary_work=True,
    )
    compactions = [row for line in (out / "server.log").read_text().splitlines()
                   if line.startswith("{") and
                   (row := json.loads(line)).get("msg") == "finished scheduled compaction"]
    cp, = compactions
    assert cp["compact-revision"] == result["cp"][0]["revision"]
    result["compacted_records"] = cp["number-of-keys-compacted"]
    result["artifact"] = out.name
    return result


def main():
    command = sys.argv[1]
    if command == "fetch":
        fetch(Path(sys.argv[2]).resolve())
    elif command == "describe":
        print(json.dumps(describe(json.loads(sys.argv[2]))))
    elif command == "timed":
        print(json.dumps(timed(json.loads(Path(sys.argv[2]).read_text()), sys.argv[5])))
    else:
        raise SystemExit(f"unknown etcd application command {command}")


if __name__ == "__main__":
    main()

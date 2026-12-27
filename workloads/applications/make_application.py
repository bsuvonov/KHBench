#!/usr/bin/python3 -I
"""Build a pinned source export once, then measure complete make invocations."""
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import time


LINUX = "db76e4b3b62c3466ba829ce49da26324be6ae1f2"
GIT = "564d0252ca632e0264ed670534a51d18a689ef5d"
GIT_OPTIONS = [f"NO_{name}=YesPlease" for name in ("TCLTK", "GETTEXT", "CURL", "EXPAT", "OPENSSL")]
BASE = {"PATH": "/usr/local/bin:/usr/bin:/bin", "LC_ALL": "C", "TZ": "UTC",
        "GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_TERMINAL_PROMPT": "0"}


def output(**row):
    print(json.dumps(row, sort_keys=True), flush=True)


def has_commit(repo, rev):
    return repo.is_dir() and subprocess.run(
        ["git", "--no-replace-objects", "-C", repo, "cat-file", "-e", rev + "^{commit}"],
        env=BASE, stderr=subprocess.DEVNULL).returncode == 0


def fetch_source(repo, project, revision):
    if has_commit(repo, revision):
        return
    if not repo.exists():
        subprocess.run(["git", "init", "--bare", repo], check=True)
    subprocess.run(["git", "--git-dir", repo, "fetch", "--no-tags", "--depth=1",
                    f"https://github.com/{project}.git", revision], check=True)
    subprocess.run(["git", "--git-dir", repo, "update-ref", "refs/heads/khbench", revision], check=True)


def describe(spec, apps):
    op = spec["operation"]
    kernel = op == "kernel_rebuild"
    if not kernel and op != "git_test_suite":
        raise ValueError("unknown make workload")
    rev = LINUX if kernel else GIT
    repo = Path(spec["build_directory"]) / ("linux.git" if kernel else "git.git")
    if spec["source_repo"] != "auto":
        repo = Path(spec["source_repo"]).resolve()
    jobs, warmups = spec["jobs"], spec["warmups"]
    if jobs == "auto":
        jobs = int(subprocess.check_output(["nproc"], env=BASE))
    if type(jobs) is not int or not 1 <= jobs <= 2**31 - 1:
        raise ValueError("jobs must be auto or a positive integer")
    if type(warmups) is not int or not 1 <= warmups <= 2**31 - 1:
        raise ValueError("warmups must be a positive integer")
    make = ["make", f"-j{jobs}"]
    env = BASE.copy()
    if kernel:
        env.update(KBUILD_BUILD_USER="heurbench", KBUILD_BUILD_HOST="heuston",
                   KBUILD_BUILD_TIMESTAMP="Wed, 16 Dec 2026 08:55:11 -0800", KBUILD_BUILD_VERSION="1")
    else:
        make.extend(GIT_OPTIONS)
    plan = dict(operation=op, revision=rev, source_repo=str(repo), jobs=jobs, warmups=warmups,
                environment=env, build=make, command=make if kernel else [*make, "test"],
                requires_block_scratch=False, scratch_bytes=(6 if kernel else 1) << 30,
                memory_bytes=(1024 if kernel else 256) << 20)
    tools = ["git", "tar", "make", "gcc", "perl"] + (["bc", "bison", "flex", "ld", "openssl"] if kernel else [])
    missing = [name for name in tools if not shutil.which(name, path=BASE["PATH"])]
    if not os.geteuid():
        plan["unavailable"] = "run make workloads as an ordinary user"
    elif kernel and os.uname().machine != "x86_64":
        plan["unavailable"] = "the native x86_64_defconfig build needs an x86-64 host"
    elif missing:
        plan["unavailable"] = "missing tools: " + ", ".join(missing)
    elif not has_commit(repo, rev):
        target = "kernel-rebuild" if kernel else "git-test-suite"
        plan["unavailable"] = f"missing {rev} in {repo}, run make {target} or set --source-repo"
    else:
        plan["tools"] = {name: subprocess.check_output([name, "--version"], env=BASE,
                         text=True).splitlines()[0] for name in ("make", "gcc", "git")}
    return plan


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as data:
        for block in iter(lambda: data.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def files(src):
    for directory, dirs, names in os.walk(src):
        dirs.sort()
        for name in sorted(names):
            yield Path(directory) / name


def metadata(src, paths):
    h = hashlib.sha256()
    count = 0
    for path in paths:
        stat = path.lstat()
        h.update(os.fsencode(path.relative_to(src)))
        h.update(f"\0{stat.st_ino} {stat.st_mode} {stat.st_size} {stat.st_mtime_ns}\n".encode())
        count += 1
    if not count:
        raise ValueError("empty kernel manifest")
    return {"files": count, "sha256": h.hexdigest()}


def kernel_state(src, sources):
    images = {name: digest(src / name) for name in (".config", "vmlinux", "arch/x86/boot/bzImage")}
    return dict(images=images, sources=metadata(src, sources),
                objects=metadata(src, (p for p in files(src) if p.suffix == ".o")))


def suite_results(log, scripts):
    raw = log.read_bytes()
    headers = sorted(re.findall(rb"^\*\*\* (t\d{4}-\S+\.sh) \*\*\*$", raw, re.M))
    results = sorted(re.findall(rb"^(?:not )?ok \d+ .*", raw, re.M))
    totals = re.findall(rb"^(fixed|success|failed|broken|total) +(\d+)$", raw, re.M)
    counts = {k.decode(): int(v) for k, v in totals}
    if not scripts or headers != scripts or len(totals) != 5 or len(counts) != 5:
        raise ValueError("incomplete or duplicated Git test scripts or summary")
    counts["skipped"] = len(re.findall(rb"^ok \d+ # skip", raw, re.M | re.I))
    if (counts["failed"] or not counts["success"] or counts["total"] != len(results) or
            counts["total"] != sum(counts[k] for k in ("success", "skipped", "failed", "fixed", "broken"))):
        raise ValueError(f"inconsistent Git test results: {counts}")
    return dict(counts, scripts=len(headers),
                outcomes_sha256=hashlib.sha256(b"\n".join(headers + results)).hexdigest())


def build(plan, src, dest, env):
    src.mkdir()
    archive = ["git", "--no-replace-objects", "-C", plan["source_repo"], "archive", plan["revision"]]
    with (dest / "build.log").open("xb") as log:
        with subprocess.Popen(archive, env=env, stdout=subprocess.PIPE, stderr=log) as export:
            subprocess.run(["tar", "-xf", "-"], cwd=src, env=env, stdin=export.stdout, stderr=log, check=True)
            export.stdout.close()
            if export.wait():
                raise ValueError("source export failed")
        if plan["operation"] == "kernel_rebuild":
            sources = list(files(src))
            subprocess.run(["make", "x86_64_defconfig"], cwd=src, env=env, stdin=subprocess.DEVNULL,
                           stdout=log, stderr=subprocess.STDOUT, check=True)
        subprocess.run(plan["build"], cwd=src, env=env, stdin=subprocess.DEVNULL, stdout=log,
                       stderr=subprocess.STDOUT, check=True)
    if plan["operation"] == "kernel_rebuild":
        return lambda log: kernel_state(src, sources)
    scripts = sorted(os.fsencode(p.name) for p in (src / "t").glob("t[0-9][0-9][0-9][0-9]-*.sh"))
    return lambda log: dict(suite_results(log, scripts), binary_sha256=digest(src / "git"))


def measure(command, src, env, log):
    # No other children run in this worker. Each wait includes make's reaped descendants.
    with log.open("xb") as stream:
        before = resource.getrusage(resource.RUSAGE_CHILDREN)
        start = time.monotonic_ns()
        proc = subprocess.run(command, cwd=src, env=env, stdin=subprocess.DEVNULL, stdout=stream,
                              stderr=subprocess.STDOUT)
        elapsed = time.monotonic_ns() - start
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
    return dict(log=log.name, returncode=proc.returncode, elapsed_ns=elapsed,
                user_us=round((after.ru_utime - before.ru_utime) * 1e6),
                system_us=round((after.ru_stime - before.ru_stime) * 1e6),
                minor_faults=after.ru_minflt - before.ru_minflt, major_faults=after.ru_majflt - before.ru_majflt,
                block_input=after.ru_inblock - before.ru_inblock, block_output=after.ru_oublock - before.ru_oublock,
                voluntary_ctx=after.ru_nvcsw - before.ru_nvcsw, involuntary_ctx=after.ru_nivcsw - before.ru_nivcsw)


def run(plan, dest, repeat):
    if not os.geteuid():
        raise ValueError("run as an ordinary user")
    env = plan["environment"]
    home = Path(env["HOME"])
    home.mkdir(parents=True)
    src = home.parent / "src"
    try:
        verify = build(plan, src, dest, env)
        reference = verify(None) if plan["operation"] == "kernel_rebuild" else None
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        output(event="make_setup", error=f"{error}, see build.log")
        return
    output(event="make_setup", operation=plan["operation"], revision=plan["revision"],
           jobs=plan["jobs"], warmups=plan["warmups"], initial=reference)
    for i in range(1 - plan["warmups"], repeat + 1):
        warm = i <= 0
        index = i + plan["warmups"] if warm else i
        log = dest / f"{'warmup' if warm else 'run'}-{index:03d}.log"
        row = dict(event="make_invocation", warmup=warm, index=index)
        try:
            row.update(measure(plan["command"], src, env, log))
            if row["returncode"]:
                raise ValueError(f"make exited with {row['returncode']}")
            row["work"] = verify(log)
            if reference is None:
                reference = row["work"]
            if row["work"] != reference:
                raise ValueError("kernel artifacts or Git outcomes changed")
        except (OSError, ValueError) as error:
            output(**row, error=f"{error}, see {log.name}")
            return
        output(**row)


if __name__ == "__main__":
    action, *args = sys.argv[1:]
    if action == "fetch-linux":
        fetch_source(Path(args[0]), "torvalds/linux", LINUX)
    elif action == "fetch-git":
        fetch_source(Path(args[0]), "git/git", GIT)
    elif action == "describe":
        output(**describe(json.loads(args[0]), Path(args[1])))
    elif action == "run":
        run(json.loads(args[0]), Path(args[1]), int(args[2]))
    else:
        raise SystemExit("expected describe, run, fetch-linux or fetch-git")

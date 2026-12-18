#!/usr/bin/env python3
"""Parse AstraOS serial logs and run official competition judge scripts."""
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("serial_log", type=Path)
    ap.add_argument("--judges", type=Path, required=True, help="Directory with judge_*.py")
    ap.add_argument("--out", type=Path, help="Optional JSON report path")
    args = ap.parse_args()

    txt = args.serial_log.read_text(errors="replace").replace("\r\n", "\n")
    report = {"scores": {}, "iozone": {}, "telemetry": [], "clean_shutdown": False}

    for line in txt.splitlines():
        if any(k in line for k in ("VMM CoW", "VMM Demand", "BCache", "Scheduler", "Tasks")):
            report["telemetry"].append(line.strip())
        if "AstraOS: all suites complete, shutting down." in line:
            report["clean_shutdown"] = True

    for grp in ("basic", "busybox", "lua", "libctest"):
        for abi in ("musl", "glibc"):
            m = re.search(
                rf"#### OS COMP TEST GROUP START {grp}-{abi} ####(.*?)#### OS COMP TEST GROUP END {grp}-{abi} ####",
                txt, re.S)
            if not m:
                continue
            r = subprocess.run([sys.executable, str(args.judges / f"judge_{grp}.py")],
                               input=m.group(1), capture_output=True, text=True, check=True)
            rows = json.loads(r.stdout)
            passed = sum(x["pass"] for x in rows)
            total  = sum(x.get("all", x.get("total", 0)) for x in rows)
            missed = [x["name"] for x in rows if x["pass"] < x.get("all", x.get("total", 0))]
            report["scores"][f"{grp}-{abi}"] = {"passed": passed, "total": total, "missed": missed}

    for abi in ("musl", "glibc"):
        m = re.search(
            rf"#### OS COMP TEST GROUP START iozone-{abi} ####(.*?)#### OS COMP TEST GROUP END iozone-{abi} ####",
            txt, re.S)
        if m and (args.judges / "judge_iozone.py").is_file():
            r = subprocess.run([sys.executable, str(args.judges / "judge_iozone.py")],
                               input=m.group(1), capture_output=True, text=True, check=True)
            rows = json.loads(r.stdout)
            report["iozone"][abi] = rows
        mc = re.search(
            rf"#### OS COMP TEST GROUP START cyclictest-{abi} ####(.*?)#### OS COMP TEST GROUP END cyclictest-{abi} ####",
            txt, re.S)
        if mc:
            ok  = len(re.findall(r"cyclictest \S+ end: success", mc.group(1)))
            tot = len(re.findall(r"cyclictest \S+ end:", mc.group(1)))
            report["scores"][f"cyclictest-{abi}"] = {"passed": ok, "total": tot}

    out_str = json.dumps(report, ensure_ascii=False, indent=2)
    if args.out:
        args.out.write_text(out_str)
    print(out_str)

if __name__ == "__main__":
    main()

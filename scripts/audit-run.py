#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the serial protocol against the scripts on the original EXT4 image."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys

SCRIPT = re.compile(r"([A-Za-z0-9_-]+)_testcode[.]sh")
RUN = re.compile(r"CSCC: (BEGIN|END) (root|musl|glibc)/([A-Za-z0-9_-]+)_testcode[.]sh"
                 r"(?: code=(\d+) ms=(\d+))?")
MARKER = re.compile(r"#### OS COMP TEST GROUP (START|END) ([A-Za-z0-9_-]+) ####")
SUMMARY = re.compile(r"CSCC: SUMMARY groups=(\d+) failed=(\d+)")
LTP_NAME = r"[A-Za-z0-9_.+-]+"
LTP_SKIP = re.compile(rf"SKIP LTP CASE ({LTP_NAME}) : (.+)")
LTP_START = re.compile(rf"RUN LTP CASE ({LTP_NAME})")
LTP_FINISH = re.compile(rf"FAIL LTP CASE ({LTP_NAME}) : (\d+)")


def directory(image, path):
    output = subprocess.check_output(["debugfs", "-R", f"ls -p {path}", str(image)],
                                     stderr=subprocess.DEVNULL, text=True)
    return [parts[5] for row in output.splitlines()
            if len(parts := row.split("/")) >= 7 and parts[2].startswith("10")]


def expected_cases(image, selection):
    groups = {(scope, match[1])
              for scope in ("root", "musl", "glibc")
              for name in directory(image, "/" if scope == "root" else "/" + scope)
              if (match := SCRIPT.fullmatch(name))}
    if selection:
        unknown = selection - {group for _, group in groups}
        if unknown:
            raise ValueError("selected groups absent from the image: " + ", ".join(sorted(unknown)))
        groups = {(scope, group) for scope, group in groups if group in selection}
    if not groups:
        raise ValueError("no test scripts found in the EXT4 image")
    return groups


def parse_serial(log):
    runs = {}
    errors = []
    active = None
    summaries = []
    shutdown = 0
    for line in log:
        if match := RUN.fullmatch(line):
            action, scope, group, code, elapsed = match.groups()
            key = (scope, group)
            if action == "BEGIN" and code is None:
                if active is not None or key in runs or summaries:
                    errors.append(f"out-of-order or duplicate BEGIN for {scope}/{group}")
                active = key
                runs[key] = {"markers": [], "body": []}
            elif action == "END" and code is not None and active == key:
                runs[key].update(code=int(code), milliseconds=int(elapsed))
                active = None
            else:
                errors.append(f"out-of-order or malformed END for {scope}/{group}")
        elif match := MARKER.fullmatch(line):
            if active is None:
                errors.append(f"official group marker outside a run: {line}")
            else:
                runs[active]["markers"].append(match.groups())
        elif match := SUMMARY.fullmatch(line):
            if active is not None:
                errors.append("summary before the last group ended")
            summaries.append(tuple(map(int, match.groups())))
        elif line == "CSCC: poweroff":
            if len(summaries) != 1:
                errors.append("poweroff before a unique group summary")
            shutdown += 1
        elif active is not None:
            runs[active]["body"].append(line)

    observed = (len(runs), sum(run.get("code") != 0 for run in runs.values()))
    if summaries != [observed]:
        errors.append(f"expected summary {observed}, observed {summaries}")
    if shutdown != 1:
        errors.append(f"expected 1 poweroff marker, observed {shutdown}")
    return runs, errors


def score(judges, group, body):
    program = judges / f"judge_{group}.py"
    if not program.is_file():
        return None
    judged = subprocess.run([sys.executable, program], input="\n".join(body) + "\n",
                            capture_output=True, text=True, timeout=60, check=True)
    rows = json.loads(judged.stdout)
    if rows and all("pass" in row and ("all" in row or "total" in row) for row in rows):
        return {
            "passed": sum(row["pass"] for row in rows),
            "total": sum(row.get("all", row.get("total")) for row in rows),
            "missed": [row["name"] for row in rows if row["pass"] < row.get("all", row.get("total"))],
        }
    return rows


def ltp_status(image, scope, body, errors):
    disk_path = "" if scope == "root" else "/" + scope
    expected = set(directory(image, disk_path + "/ltp/testcases/bin"))
    starts, finishes, exits, skipped = Counter(), Counter(), Counter(), Counter()
    for line in body:
        if match := LTP_START.fullmatch(line):
            starts[match[1]] += 1
        if match := LTP_FINISH.fullmatch(line):
            finishes[match[1]] += 1
            exits[int(match[2])] += 1
        if match := LTP_SKIP.fullmatch(line):
            skipped[match[1]] += 1
    missing = sorted(expected - finishes.keys() - skipped.keys())
    if (starts != finishes or any(n != 1 for n in starts.values()) or
            any(n != 1 for n in skipped.values()) or starts.keys() & skipped.keys()):
        errors.append(f"{scope}/ltp: unpaired or repeated case records")
    if missing:
        errors.append(f"{scope}/ltp: {len(missing)} image files without a completed case record")
    return {"expected": len(expected), "started": starts.total(), "finished": finishes.total(),
            "skipped": sorted(skipped), "missing": missing, "exit_codes": dict(sorted(exits.items()))}


def benchmark_status(group, body):
    if group in ("cyclictest", "iperf", "netperf"):
        status = Counter()
        for line in body:
            if match := re.fullmatch(rf"====== {group} \S+ end: (\w+) ======", line):
                status[match[1]] += 1
        return dict(status)
    if group == "unixbench":
        return {match[1]: float(match[2]) for line in body
                if (match := re.fullmatch(r"Unixbench (.*) test\([\w/]+\): (\d+(?:\.\d+)?)", line))}
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("serial", type=Path)
    parser.add_argument("--groups", help="comma-separated selection given to run-qemu.sh")
    parser.add_argument("--judges", type=Path, help="judge directory from oskernel-testsuits-cooperation")
    parser.add_argument("--require-functional", action="store_true",
                        help="exit nonzero when a public functional judge reports a missed check")
    args = parser.parse_args()
    if args.require_functional and not args.judges:
        parser.error("--require-functional needs --judges")
    if args.judges and not (args.judges / "judge_basic.py").is_file():
        parser.error("--judges must name the directory containing judge_basic.py")

    expected = expected_cases(args.image, set(args.groups.split(",")) if args.groups else None)
    runs, errors = parse_serial(args.serial.read_text(errors="replace").splitlines())
    for key in sorted(expected - runs.keys()):
        errors.append(f"missing group {'/'.join(key)}")
    for key in sorted(runs.keys() - expected):
        errors.append(f"unexpected group {'/'.join(key)}")

    output = {}
    for (scope, group), run in runs.items():
        key = f"{scope}/{group}"
        result = {name: run[name] for name in ("code", "milliseconds") if name in run}
        if run.get("code") != 0:
            errors.append(f"{key}: shell exit {run.get('code')}")
        names = (group,) if scope == "root" else (group, f"{group}-{scope}")
        if all(run["markers"] != [("START", name), ("END", name)] for name in names):
            errors.append(f"{key}: missing, unpaired or unexpected official markers")
        if args.judges:
            try:
                judged = score(args.judges, group, run["body"])
                if judged is not None:
                    result["judge"] = judged
                if (args.require_functional and isinstance(judged, dict) and judged["missed"]):
                    errors.append(f"{key}: {len(judged['missed'])} missed items in public judge")
            except (subprocess.SubprocessError, ValueError, OSError) as exc:
                errors.append(f"{key}: judge error: {exc}")
        if group == "ltp":
            indicators = ltp_status(args.image, scope, run["body"], errors)
        else:
            indicators = benchmark_status(group, run["body"])
        if indicators is not None:
            result["indicators"] = indicators
        output[key] = result

    print(json.dumps({"groups": output, "errors": errors}, ensure_ascii=False, indent=2))
    return bool(errors)


if __name__ == "__main__":
    sys.exit(main())

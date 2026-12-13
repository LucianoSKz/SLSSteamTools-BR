#!/usr/bin/env python3
"""Per-file gcov report over a --coverage build tree.

Usage: coverage_report.py <build_dir> [output_file]

For each .gcda, gcov runs in place in the object's own directory: older gcov
(GCC 11 on the CI runner) fails to find data through symlinked .gcda/.gcno
copies in a scratch dir, silently reporting 0.00% for test-only objects.
Modern gcov prints the per-file summary on stdout, which is what we parse
(the .gcov files it also drops next to the objects are ignored). Only src/**
files are reported; duplicates across targets keep the highest executed count.
"""
import glob
import os
import re
import subprocess
import sys

SUMMARY_RE = re.compile(r"File '(.+?)'\nLines executed:([\d.]+)% of (\d+)")


def collect(build_dir):
    found = {}
    for gcda in glob.glob(os.path.join(build_dir, "**/*.gcda"), recursive=True):
        gcda = os.path.abspath(gcda)
        base = os.path.basename(gcda)[:-5]
        gcno = gcda[:-5] + ".gcno"
        if not os.path.exists(gcno):
            continue
        r = subprocess.run(["gcov", "-o", ".", base + ".gcno"],
                           cwd=os.path.dirname(gcda),
                           capture_output=True, text=True)
        for m in SUMMARY_RE.finditer(r.stdout):
            path = m.group(1)
            # Normalize to repo-relative src/... regardless of checkout depth
            # (CI paths contain the repo name twice: work/<repo>/<repo>/src/...).
            idx = path.rfind("/src/")
            if idx >= 0:
                path = path[idx + 1:]
            if not path.startswith("src/"):
                continue
            pct = float(m.group(2))
            lines = int(m.group(3))
            executed = round(pct / 100 * lines)
            prev = found.get(path)
            if prev is None or executed > prev[2]:
                found[path] = (pct, lines, executed)
    return found


def main():
    build_dir = sys.argv[1] if len(sys.argv) > 1 else "build_cov"
    output = sys.argv[2] if len(sys.argv) > 2 else "coverage-report.txt"
    found = collect(build_dir)
    total_lines = sum(v[1] for v in found.values())
    total_exec = sum(v[2] for v in found.values())
    total_pct = (100.0 * total_exec / total_lines) if total_lines else 0.0
    lines = [f"TOTAL {total_pct:.1f}% ({total_exec}/{total_lines} src lines)", ""]
    for path, (pct, n, _ex) in sorted(found.items(), key=lambda kv: kv[1][0]):
        lines.append(f"{pct:6.2f}% {n:6d} {path}")
    report = "\n".join(lines) + "\n"
    with open(output, "w") as fh:
        fh.write(report)
    print(lines[0])
    print(f"wrote {output} ({len(found)} files)")


if __name__ == "__main__":
    main()

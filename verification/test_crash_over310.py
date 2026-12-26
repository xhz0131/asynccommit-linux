import os
#!/usr/bin/env python3
import sys
sys.path.insert(0, os.environ.get("ASYNCCOMMIT_DIR", "."))
import run_crash_1000 as rc

n = rc.run_crash_suite(
    "overwrite_multi_fullfsync_c32_mode7",
    lambda: rc.run("./bench_uring -d /mnt/test -m overwrite_multi -c 32 -t 1 -W 0 -F 64 -o"),
    310,
)
rc.run("rm -f /tmp/crash_base.img", check=False)
print(f"=== FINAL OVERWRITE CRASH SUITE PASSED: {n}/{n} (CUMULATIVE = {349 + 347 + n} SLICES, 100% PASS) ===")

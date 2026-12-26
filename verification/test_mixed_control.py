import os
#!/usr/bin/env python3
import sys
sys.path.insert(0, os.environ.get("ASYNCCOMMIT_DIR", "."))
import run_crash_1000 as rc

# Temporarily override echo 7 -> mode 0 to test vanilla Linux 7.3.9 on mixed_meta_rename_unlink!
orig_run = rc.run
def run_mode0(cmd, check=True, capture=False):
    if cmd == "echo 7 > /sys/kernel/async_commit/mode":
        cmd = "echo 0 > /sys/kernel/async_commit/mode"
    return orig_run(cmd, check=check, capture=capture)

rc.run = run_mode0
rc.run_crash_suite("CONTROL_mixed_meta_mode0", rc.run_mixed_meta_workload, 60)

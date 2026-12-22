# SPDX-License-Identifier: BSD-3-Clause
"""Start displayctl with a terminal on stdin and provide an explicit answer."""
import os
import pty
import subprocess
import sys

master, slave = pty.openpty()
try:
    with subprocess.Popen(sys.argv[2:], stdin=slave) as child:
        os.close(slave)
        slave = -1
        os.write(master, (sys.argv[1] + '\n').encode())
        try:
            status = child.wait(timeout=25)
        except subprocess.TimeoutExpired:
            child.kill()
            raise
finally:
    os.close(master)
    if slave >= 0:
        os.close(slave)
sys.exit(status)

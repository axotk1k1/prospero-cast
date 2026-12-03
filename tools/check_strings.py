#!/usr/bin/env python3
"""Fail when a binary's printable strings hold a private IP address or something shaped
like a stream key. Loopback and 0.0.0.0 are not private network addresses."""
import ipaddress
import re
import subprocess
import sys

text = subprocess.run(["strings", "-a", "-n", "6", sys.argv[1]], check=True,
                      capture_output=True, text=True).stdout
private = [ipaddress.ip_network(n) for n in
           ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16", "100.64.0.0/10")]
problems = []
for line in text.splitlines():
    for match in re.findall(r"(?<![\d.])(?:\d{1,3}\.){3}\d{1,3}(?![\d.])", line):
        try:
            address = ipaddress.ip_address(match)
        except ValueError:
            continue
        if any(address in net for net in private):
            problems.append(f"private address: {line.strip()}")
    # YouTube: xxxx-xxxx-xxxx-xxxx(-xxxx); Twitch: live_<digits>_<token>
    if re.search(r"(?<![\w-])(?=[a-z0-9-]*\d)(?:[a-z0-9]{4}-){3,4}[a-z0-9]{4}(?![\w-])", line) \
            or re.search(r"live_\d+_[A-Za-z0-9]{20,}", line):
        problems.append(f"possible stream key: {line.strip()}")
print("\n".join(problems) if problems else
      f"{sys.argv[1]}: {len(text.splitlines())} strings, no private addresses or stream keys")
sys.exit(bool(problems))

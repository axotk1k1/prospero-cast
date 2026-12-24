"""The instruction decoder and trampoline of tools/shell_overlay/x86_hook.h, checked against objdump."""
import re
import shutil
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def build():
    (ROOT / "build").mkdir(exist_ok=True)
    binary = ROOT / "build" / "x86-hook-sim-bin"
    subprocess.run(["cc", "-O1", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-o", binary, "tests/x86_hook_sim.c"],
                   cwd=ROOT, check=True)
    return binary


class X86Hook(unittest.TestCase):
    def test_trampoline_runs(self):
        out = subprocess.run([build(), "run"], capture_output=True, text=True, timeout=30)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)

    @unittest.skipUnless(shutil.which("objdump") and Path("/usr/lib/libc.so.6").exists(), "needs objdump and libc")
    def test_lengths_agree_with_objdump(self):
        binary = build()
        library = "/usr/lib/libc.so.6"
        header = subprocess.run(["objdump", "-h", library], capture_output=True, text=True, check=True).stdout
        text = re.search(r"\.text\s+([0-9a-f]+)\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)", header)
        size, vma, offset = (int(x, 16) for x in text.groups())
        size = min(size, 600000)  # a large part of libc, with SSE and AVX code
        dump = subprocess.run(["objdump", "-d", "-w", "--no-show-raw-insn", f"--start-address={vma}",
                               f"--stop-address={vma + size}", library], capture_output=True, text=True, check=True).stdout
        addresses = [int(m.group(1), 16) - vma for m in re.finditer(r"^\s+([0-9a-f]+):\t", dump, re.M)]
        lengths = {a: b - a for a, b in zip(addresses, addresses[1:])}
        got = subprocess.run([binary, "decode", library, str(offset), str(size)], capture_output=True, text=True,
                             timeout=120).stdout.split("\n")
        wrong = checked = unknown = 0
        examples = []
        for line in got:
            fields = line.split()
            if len(fields) < 2 or int(fields[0]) not in lengths:
                continue
            checked += 1
            if fields[1] == "0":
                unknown += 1
                break  # the decoder stops where it does not understand
            if int(fields[1]) != lengths[int(fields[0])]:
                wrong += 1
                if len(examples) < 5:
                    examples.append((fields[0], fields[1], lengths[int(fields[0])]))
        self.assertGreater(checked, 50000)
        self.assertEqual(wrong, 0, f"wrong lengths (offset, ours, objdump's): {examples}")
        self.assertEqual(unknown, 0, "the decoder stopped at an instruction it does not understand")


if __name__ == "__main__":
    unittest.main()

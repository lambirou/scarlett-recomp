#!/usr/bin/env python3
"""Synthetic-log checks for tools/startup/mesh86_trace_report.py."""

from __future__ import annotations

from contextlib import redirect_stderr, redirect_stdout
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
TOOLS_STARTUP = ROOT / "tools" / "startup"
TOOL = TOOLS_STARTUP / "mesh86_trace_report.py"
sys.path.insert(0, str(TOOLS_STARTUP))
import mesh86_trace_report  # noqa: E402


KEY = "0123456789abcdef"
DESCRIPTOR = "00000000,00040180,00000020,31016fac"

PLACEMENT = (
    "x2w-d3d12 Device::slot133(CreatePlacedResourceX?) linear buffer "
    "address=0x0000018000000000 base=0x0000018000000000 type=0x20000 offset=0x0 "
    "width=0x1000 flags=0x0 use=gpu-read existing-heaps=0x00000000 share=0x00000000 "
    "-> 0x00000000 copied at submit gpuva=0x00007ff700001000\n"
)
MATERIAL = (
    f"x2w-mesh86 material refused list=0x0000000000001234 mesh86={KEY} stage=mesh srv=t20 "
    "root=1 table_offset=0x40 root_type=0 needed=128 size=0 stride=0 "
    f"descriptor={DESCRIPTOR} format=0 first=0 elements=0 element_stride=0 flags=0 "
    "reason=an input is in a placed buffer that does not alias title memory\n"
)
TRACE = (
    "x2w-mesh86-trace call=7 input=root-srv range=fixed-span bytes=4 placement=copy lease=matched writer-submit=41\n"
    "x2w-mesh86-trace call=7 input=arguments range=fixed-span bytes=12 placement=copy lease=absent writer-submit=0\n"
    "x2w-mesh86-trace call=7 input=root-srv copy-slot=15 source=upload queue=copy submit=41 range=covers-placement\n"
    "x2w-mesh86-trace call=7 input=root-srv order=wait writer-submit=41 fence-submit=41\n"
    "x2w-mesh86-trace call=7 stage=submit outcome=forwarded submit=42 queue=direct signal=enqueued\n"
)


def run_main(argv: list[str]) -> tuple[int, str, str]:
    stdout = io.StringIO()
    stderr = io.StringIO()
    with redirect_stdout(stdout), redirect_stderr(stderr):
        code = mesh86_trace_report.main(argv)
    return code, stdout.getvalue(), stderr.getvalue()


class Mesh86TraceReportTests(unittest.TestCase):
    def test_full_correlation_and_mirrored_trap_log(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            logs = Path(temporary) / "logs"
            logs.mkdir()
            (logs / "stderr.txt").write_text(PLACEMENT + MATERIAL + TRACE, encoding="utf-8")
            (logs / "trap.log").write_text(MATERIAL, encoding="utf-8")
            (logs / "unrelated.out").write_text(
                "x2w-d3d12-debug private-title C:\\Users\\alice\\secret\\game.exe\n", encoding="utf-8"
            )

            report = mesh86_trace_report.format_report(
                mesh86_trace_report.analyze(logs, mesh86_key=KEY)
            )

            self.assertIn("- Log files scanned: `3`", report)
            self.assertIn("- Descriptor matches: `1`", report)
            self.assertIn("- Trace calls observed: `1`", report)
            self.assertIn("unique root-srv call auto-selected", report)
            self.assertIn(f"`{DESCRIPTOR}`", report)
            self.assertIn("0x0000018000000000 +128", report)
            self.assertIn("0x0000018000000000 +0x1000 (not aliased)", report)
            self.assertIn("copied-at-submit use=gpu-read", report)
            self.assertIn("writer-submit=41, fence-submit=41", report)
            self.assertIn("queue=copy submit=41 slot=15 source=upload range=covers-placement", report)
            self.assertIn("queue=direct submit=42 outcome=forwarded", report)
            self.assertIn("`none`", report)
            self.assertNotIn("private-title", report)
            self.assertNotIn("alice", report)
            self.assertEqual(
                len(mesh86_trace_report.analyze(logs, address=0x0000018000000040).descriptors), 1
            )

            argv = [str(logs), "--mesh86-key", KEY, "--srv", "t20"]
            code, stdout, stderr = run_main(argv)
            self.assertEqual((code, stderr), (0, ""))
            self.assertEqual(stdout, report)
            process = subprocess.run(
                [sys.executable, "-B", str(TOOL), *argv],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(process.returncode, 0, process.stderr)
            self.assertEqual(process.stdout, report)
            self.assertEqual(process.stderr, "")

    def test_unrelated_placement_is_not_attributed(self) -> None:
        unrelated = PLACEMENT.replace("0x0000018000000000", "0x0000019000000000")
        unrelated = unrelated.replace("copied at submit", "shared")
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(unrelated + MATERIAL + TRACE, encoding="utf-8")

            report = mesh86_trace_report.format_report(
                mesh86_trace_report.analyze(log, mesh86_key=KEY)
            )

            self.assertIn("| placement | `missing` | `missing` |", report)
            self.assertIn("| backing | `missing` | `missing` |", report)
            self.assertIn("placement, backing", report)
            self.assertIn("writer-submit=41, fence-submit=41", report)
            self.assertNotIn("0x0000019000000000", report)
            self.assertNotIn("`shared`", report)

    def test_earlier_full_cover_wins_over_later_exact_base(self) -> None:
        exact_address = 0x0000018000000080
        exact_descriptor = "00000080,00040180,00000020,31016fac"
        material = MATERIAL.replace(DESCRIPTOR, exact_descriptor)
        later_exact = PLACEMENT.replace("0x0000018000000000", "0x0000018000000080")
        later_exact = later_exact.replace("copied at submit", "shared")
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(PLACEMENT + material + later_exact + TRACE, encoding="utf-8")

            report = mesh86_trace_report.format_report(
                mesh86_trace_report.analyze(log, mesh86_key=KEY)
            )

            self.assertIn("| placement | `0x0000018000000000 +0x1000 (not aliased)` |", report)
            self.assertIn("copied-at-submit use=gpu-read", report)
            self.assertNotIn("`shared`", report)
            self.assertIn("`none`", report)
            self.assertNotIn(f"0x{exact_address:016x} +0x1000", report)

    def test_partial_placement_is_diagnostic_only(self) -> None:
        partial = PLACEMENT.replace("width=0x1000", "width=0x40")
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(partial + MATERIAL + TRACE, encoding="utf-8")

            report = mesh86_trace_report.format_report(
                mesh86_trace_report.analyze(log, mesh86_key=KEY)
            )

            self.assertIn("| placement | `missing` | `missing` |", report)
            self.assertIn("| backing | `missing` | `missing` |", report)
            self.assertIn("placement-coverage", report)
            self.assertIn("partial-placement-matches=1", report)
            self.assertIn("0x0000018000000000+0x40", report)
            self.assertNotIn("copied-at-submit use=gpu-read", report)
            self.assertNotIn("`none`", report)

    def test_view_token_reports_missing_guest_range(self) -> None:
        token_material = MATERIAL.replace(
            DESCRIPTOR, "56573258,00000001,00000012,00000000"
        )
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(token_material, encoding="utf-8")

            report = mesh86_trace_report.format_report(
                mesh86_trace_report.analyze(log, mesh86_key=KEY)
            )

            self.assertIn("(`view-token`)", report)
            self.assertIn("guest-address/range", report)
            self.assertIn("trace-call", report)
            self.assertIn("write-generation", report)
            self.assertNotIn("raw-v#", report)

    def test_generic_placement_backing_is_read(self) -> None:
        generic = (
            "x2w-d3d12 Device::slot133(CreatePlacedResourceX?) address=0x0000018000000000 "
            "base=0x0000018000000000 offset=0x0 width=0x1000 flags=0x0 state=0x0 clear=0x0 "
            "riid=ID3D12Resource -> 0x00000000 aliased gpuva=0x00007ff700001000 "
            "type=0x20000 backing=shared\n"
        )
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(generic + MATERIAL + TRACE.replace("placement=copy", "placement=alias"),
                           encoding="utf-8")

            report = mesh86_trace_report.format_report(
                mesh86_trace_report.analyze(log, mesh86_key=KEY)
            )

            self.assertIn("0x0000018000000000 +0x1000 (aliased)", report)
            self.assertIn("| backing | `shared` |", report)
            self.assertIn("`none`", report)

    def test_trace_only_selection_does_not_require_a_descriptor(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(TRACE, encoding="utf-8")

            code, stdout, stderr = run_main([str(log), "--call", "7"])

            self.assertEqual((code, stderr), (0, ""))
            self.assertIn("stderr.txt:1 call=7 input=root-srv", stdout)
            self.assertIn("| descriptor | `missing` (`missing`) | `missing` |", stdout)
            self.assertIn("descriptor, guest-address/range, placement", stdout)

    def test_trace_address_supplies_guest_range_when_descriptor_is_absent(self) -> None:
        addressed = (
            "x2w-mesh86-trace call=8 input=root-srv address=0x0000018000000000 bytes=4 "
            "placement=copy lease=matched writer-submit=51\n"
            "x2w-mesh86-trace call=8 input=root-srv copy-slot=15 source=upload queue=copy submit=51 "
            "range=covers-placement\n"
            "x2w-mesh86-trace call=8 input=root-srv order=wait writer-submit=51 fence-submit=51\n"
            "x2w-mesh86-trace call=8 stage=submit outcome=forwarded submit=52 queue=direct signal=enqueued\n"
        )
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text(PLACEMENT + addressed, encoding="utf-8")

            code, stdout, stderr = run_main([str(log), "--call", "8"])

            self.assertEqual((code, stderr), (0, ""))
            self.assertIn("0x0000018000000000 +4", stdout)
            self.assertIn("stderr.txt:2", stdout)
            self.assertIn("descriptor", stdout)
            self.assertNotIn("descriptor, guest-address/range", stdout)

    def test_cli_rejects_invalid_descriptor(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "stderr.txt"
            log.write_text("", encoding="utf-8")
            code, stdout, stderr = run_main([str(log), "--descriptor", "1,2,3"])
            self.assertEqual(code, 1)
            self.assertEqual(stdout, "")
            self.assertIn("four hexadecimal", stderr)


if __name__ == "__main__":
    unittest.main()

"""Publish placed buffer SRVs by address, sample them in translated draws, and check refusals."""
from pathlib import Path
import re
import sys
import tempfile

from startup_address_srv_check import draw_texture

HEX = r"0x[0-9a-f]+"


def check_refusal_lines(log):
    prefix = r"x2w-d3d12 Device::slot70 "
    buffer_unavailable = (
        prefix
        + r"unavailable buffer at the supplied address: reason=buffer_unavailable "
        + r"res\{dim=1 fmt=0 size=256x1x1 mips=1 layout=0x1 flags=0x0 align=0 samples=1/0\} "
        + r"view\{dim=1 fmt=39 map=0x1688 first=FIRST count=4 stride=0 flags=0x1 \(buffer views are not supported\)\} "
        + rf"dest={HEX} dest_in_view_heap=1 address={HEX} address_readable=1"
    )
    expected = [
        buffer_unavailable.replace("FIRST", "4"),  # injected wrapper allocation failure
        buffer_unavailable.replace("FIRST", "0"),  # unaligned interior address
        prefix
        + r"unavailable acceleration structure at the supplied address: reason=as_wrong_state "
        + r"res\{dim=1 fmt=0 size=256x1x1 mips=1 layout=0x1 flags=0x0 align=0 samples=1/0\} "
        + r"view\{dim=11 fmt=0 map=0x1688 raw=(00000000,){5}00000000 "
        + r"\(acceleration structure view\)\} "
        + rf"dest={HEX} dest_in_view_heap=1 address={HEX} address_readable=1",
        buffer_unavailable.replace("FIRST", "0"),  # unplaced raw view at page + 1
        buffer_unavailable.replace("FIRST", "0"),  # unplaced raw view before stride-16 publication
    ]
    lines = [line.rstrip() for line in log.splitlines() if "Device::slot70" in line]
    if len(lines) != len(expected):
        raise AssertionError(f"{len(lines)} slot 70 lines, expected {len(expected)}:\n" + "\n".join(lines))
    for line, pattern in zip(lines, expected):
        if not re.fullmatch(pattern, line):
            raise AssertionError(f"slot 70 line does not match\n  line     {line}\n  expected {pattern}")


def check(directory, consumer, backend, deferred):
    hlsl = (
        "ByteAddressBuffer b : register(t0);\n"
        "float4 main(float4 p : SV_Position) : SV_Target {\n"
        "  return float4(float(b.Load(0)) / 255.0, 0, 0, 1);\n"
        "}\n"
    )
    trap_log = directory / "trap.log"
    modes = {"X2W_TEST_ADDRESS_BUFFER_SRV": "1", "X2W_TRAP_LOG": str(trap_log), "X2W_D3D12_BUDGET": "1",
             "X2W_D3D12_INLINE_DESCRIPTORS": "1", "X2W_D3D12_VIEW_CONTENT_TOKENS": "1",
             "X2W_D3D12_DEFER_ADDRESS_SRV": "1" if deferred else "0"}
    actual = draw_texture(
        directory,
        consumer,
        backend,
        hlsl,
        modes,
        binding="srv 0 buf table 0 0",
    )
    if actual is None:
        return 77
    values = (17, 63, 141, 141, 99, 17, 201, 201, 55, 77, 55, 201, 201, 173, 173, 99)
    row = b"".join(bytes((v, 0, 0, 255)) for v in values)
    expected = row * 4
    if actual != expected:
        raise AssertionError(f"actual {actual.hex()} expected {expected.hex()}")
    log = trap_log.read_text(errors="replace")
    check_refusal_lines(log)
    eager = re.findall(r"slot70 address SRV upload mode=\w+ objects=\d+ payloadBytes=\d+ committedBytes=(\d+)", log)
    logical = re.findall(r"slot70 address SRV deferred objects=(\d+) logicalBytes=(\d+)", log)
    if deferred:
        if eager or not logical or int(logical[-1][0]) < 64:
            raise AssertionError(f"expected only deferred slot70 upload windows, got eager={eager} deferred={logical}")
        print(f"{backend}: deferred address SRVs kept {logical[-1][0]} windows ({logical[-1][1]} logical bytes) with no eager upload")
    elif not eager or max(map(int, eager)) < 64 * 65536 or logical:
        raise AssertionError(f"expected committed slot70 upload windows, got eager={eager} deferred={logical}")
    else:
        print(f"{backend}: eager address SRVs committed at least {max(map(int, eager))} bytes")
    print(f"{backend}: placed, unplaced, structured, and refused buffer memory SRVs returned exact pixels")
    return 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        for mode in ("eager", "deferred"):
            directory = Path(temporary) / mode
            directory.mkdir()
            status = check(directory, *sys.argv[1:], mode == "deferred")
            if status:
                sys.exit(status)

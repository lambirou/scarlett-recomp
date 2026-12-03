#!/usr/bin/env python3
"""Correlate existing Mesh86 SRV evidence from startup logs.

This is a read-only companion to ``X2W_MESH86_WRITER_TRACE``. It joins the
material-refusal descriptor, the matching slot-133 placement, and the selected
``x2w-mesh86-trace`` call. Fields that the logs do not contain are reported as
missing; the tool never infers a call from line order alone.

Usage:
  mesh86_trace_report.py LOG_PATH [--mesh86-key KEY] [--srv tN] [--stage mesh|pixel]
                        [--descriptor D0,D1,D2,D3] [--address 0xADDR]
                        [--call N] [--limit N]

Standard library only. The report contains normalized numeric fields and log
basenames, not arbitrary log text or paths.
"""

from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import dataclass, field
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from triage_run import iter_log_files  # noqa: E402


VIEW_TOKEN_MAGIC = 0x56573258
RE_MATERIAL = re.compile(
    r"^x2w-mesh86 material refused list=\S+ mesh86=(?P<key>[0-9a-fA-F]{16}) "
    r"stage=(?P<stage>mesh|pixel) srv=t(?P<srv>[0-9]+) root=(?P<root>[0-9]+) "
    r"table_offset=(?P<table_offset>0x[0-9a-fA-F]+) root_type=[0-9]+ "
    r"needed=(?P<needed>[0-9]+) size=(?P<size>[0-9]+) stride=(?P<stride>[0-9]+) "
    r"descriptor=(?P<descriptor>[0-9a-fA-F]{8}(?:,[0-9a-fA-F]{8}){3}) "
    r"format=[0-9]+ first=[0-9]+ elements=[0-9]+ element_stride=[0-9]+ flags=[0-9]+ "
    r"reason=.*$"
)
RE_TRACE = re.compile(r"^x2w-mesh86-trace call=(?P<call>[0-9]+) (?P<body>.+)$")
SLOT133 = r"^x2w-d3d12 Device::slot133\(CreatePlacedResourceX\?\) "
RE_LINEAR_PLACEMENT = re.compile(
    SLOT133
    + r"linear buffer address=(?P<address>\S+) base=\S+ type=\S+ offset=\S+ "
      r"width=(?P<width>\S+) flags=\S+ use=(?P<use>\S+) existing-heaps=\S+ share=\S+ "
      r"-> (?P<hr>\S+) (?P<backing>shared|copied at submit) gpuva=(?P<gpuva>\S+)$"
)
RE_GENERIC_PLACEMENT = re.compile(
    SLOT133
    + r"address=(?P<address>\S+) base=\S+ offset=\S+ width=(?P<width>\S+) flags=\S+ "
      r"state=\S+ clear=\S+ riid=\S+ -> (?P<hr>\S+) (?P<alias>aliased|not aliased) "
      r"gpuva=(?P<gpuva>\S+) type=\S+ backing=(?P<backing>[a-z-]+)"
)
RE_TRACE_FIELD = re.compile(r"(?:^| )([a-z][a-z0-9-]*)=([^ ]+)")


@dataclass(frozen=True)
class EvidenceLine:
    source: str
    text: str


@dataclass(frozen=True)
class DescriptorRecord:
    source: str
    key: str | None
    stage: str | None
    srv: int | None
    root: int | None
    table_offset: int | None
    words: tuple[int, int, int, int]
    address: int | None
    byte_count: int | None
    decoded_as: str
    needed: int | None
    size: int | None
    stride: int | None


@dataclass(frozen=True)
class PlacementRecord:
    source: str
    address: int
    width: int
    backing: str | None
    alias: str | None
    gpuva: int | None
    use: str | None
    success: bool


@dataclass(frozen=True)
class TraceRow:
    source: str
    fields: dict[str, str]


@dataclass
class TraceCall:
    call: int
    rows: list[TraceRow] = field(default_factory=list)


@dataclass
class Correlation:
    descriptor: DescriptorRecord | None
    trace: TraceCall | None
    placement: PlacementRecord | None
    input_row: TraceRow | None
    copy_row: TraceRow | None
    order_row: TraceRow | None
    submit_row: TraceRow | None
    missing: list[str]
    notes: list[str]


@dataclass
class Report:
    files_scanned: int
    descriptors: list[DescriptorRecord]
    trace_calls: list[TraceCall]
    correlations: list[Correlation]
    notes: list[str]


def _hex_value(text: str) -> int:
    return int(text, 16)


def _optional_hex(text: str | None) -> int | None:
    if not text:
        return None
    try:
        return _hex_value(text)
    except ValueError:
        return None


def _parse_descriptor_arg(text: str) -> tuple[int, int, int, int]:
    words = re.split(r"[\s,]+", text.strip())
    if len(words) != 4 or any(re.fullmatch(r"[0-9a-fA-F]{1,8}", word) is None for word in words):
        raise ValueError("--descriptor must contain four hexadecimal 32-bit words")
    values = [int(word, 16) for word in words]
    return values[0], values[1], values[2], values[3]


def decode_vsharp(words: tuple[int, int, int, int]) -> tuple[int | None, int | None, str]:
    """Decode the raw guest V# fields that the material trace prints.

    The address uses the low dword and the low 16 bits of word 1. Word 1's
    stride field is bits 30:16; word 2 is the record count. View-token words
    identify a desktop view record and do not carry a guest address here.
    """
    if words[0] == VIEW_TOKEN_MAGIC:
        return None, None, "view-token"
    address = words[0] | ((words[1] & 0xFFFF) << 32)
    stride = (words[1] >> 16) & 0x7FFF
    records = words[2]
    if address == 0 or address >> 48:
        return None, None, "invalid-v#-address"
    if stride == 0 or stride > 2048:
        return address, None, "invalid-v#-stride"
    byte_count = records * stride
    if byte_count > (1 << 63):
        return address, None, "v#-range-overflow"
    return address, byte_count, "raw-v#"


def _descriptor_from_material(match: re.Match[str], source: str) -> DescriptorRecord:
    d0, d1, d2, d3 = match.group("descriptor").split(",")
    words = (int(d0, 16), int(d1, 16), int(d2, 16), int(d3, 16))
    address, byte_count, decoded_as = decode_vsharp(words)
    return DescriptorRecord(
        source=source,
        key=match.group("key").lower(),
        stage=match.group("stage"),
        srv=int(match.group("srv")),
        root=int(match.group("root")),
        table_offset=_hex_value(match.group("table_offset")),
        words=words,
        address=address,
        byte_count=byte_count,
        decoded_as=decoded_as,
        needed=int(match.group("needed")),
        size=int(match.group("size")),
        stride=int(match.group("stride")),
    )


def _descriptor_from_argument(words: tuple[int, int, int, int], *, key: str | None = None,
                              stage: str | None = None, srv: int | None = None) -> DescriptorRecord:
    address, byte_count, decoded_as = decode_vsharp(words)
    return DescriptorRecord(
        source="argument",
        key=key.lower() if key else None,
        stage=stage,
        srv=srv,
        root=None,
        table_offset=None,
        words=words,
        address=address,
        byte_count=byte_count,
        decoded_as=decoded_as,
        needed=None,
        size=None,
        stride=None,
    )


def _trace_fields(body: str) -> dict[str, str]:
    reason_at = body.find(" reason=")
    if reason_at >= 0:
        fields_text = body[:reason_at]
        fields = {match.group(1): match.group(2) for match in RE_TRACE_FIELD.finditer(fields_text)}
        fields["reason"] = body[reason_at + len(" reason="):]
        return fields
    return {match.group(1): match.group(2) for match in RE_TRACE_FIELD.finditer(body)}


def _placement_from_match(match: re.Match[str], source: str, linear: bool) -> PlacementRecord | None:
    address = _optional_hex(match.group("address"))
    width = _optional_hex(match.group("width"))
    if address is None or width is None:
        return None
    hr = _optional_hex(match.group("hr"))
    if linear:
        backing = match.group("backing").replace(" ", "-")
        alias = "aliased" if backing == "shared" else "not aliased"
        use = match.group("use")
    else:
        backing = match.group("backing")
        alias = match.group("alias")
        use = None
    return PlacementRecord(
        source=source,
        address=address,
        width=width,
        backing=backing,
        alias=alias,
        gpuva=_optional_hex(match.group("gpuva")),
        use=use,
        success=hr == 0,
    )


def _evidence_lines(log_target: Path) -> tuple[list[EvidenceLine], int]:
    files = iter_log_files(log_target)
    mirrored: dict[Path, Counter[str]] = {}
    for path in files:
        if path.name.lower() == "trap.log" and (path.parent / "stderr.txt") in files:
            seen: Counter[str] = Counter()
            try:
                with (path.parent / "stderr.txt").open("r", encoding="utf-8", errors="replace") as handle:
                    seen.update(line.rstrip("\r\n") for line in handle)
            except OSError:
                pass
            mirrored[path] = seen

    evidence: list[EvidenceLine] = []
    for path in files:
        budget = mirrored.get(path)
        try:
            with path.open("r", encoding="utf-8", errors="replace") as handle:
                for number, line in enumerate(handle, 1):
                    text = line.rstrip("\r\n")
                    if budget is not None and budget[text] > 0:
                        budget[text] -= 1
                        continue
                    evidence.append(EvidenceLine(f"{path.name}:{number}", text))
        except OSError:
            continue
    return evidence, len(files)


def _source_key(source: str) -> tuple[str, int] | None:
    match = re.fullmatch(r"(?P<file>.+):(?P<line>[0-9]+)", source)
    if match is None:
        return None
    return match.group("file"), int(match.group("line"))


def _descriptor_matches(record: DescriptorRecord, args: argparse.Namespace) -> bool:
    if args.mesh86_key and (record.key or "").lower() != args.mesh86_key.lower():
        return False
    if args.stage and record.stage != args.stage:
        return False
    if args.srv is not None and record.srv != args.srv:
        return False
    if args.descriptor is not None and record.words != args.descriptor:
        return False
    if args.address is not None:
        if record.address is None:
            return False
        end = record.address + (record.byte_count or 1)
        if not (record.address <= args.address < end):
            return False
    return True


def _root_input_rows(call: TraceCall) -> list[TraceRow]:
    return [row for row in call.rows if row.fields.get("input") == "root-srv"]


def _row_mentions_address(row: TraceRow, start: int, width: int) -> bool:
    address = _optional_hex(row.fields.get("address"))
    if address is None:
        return False
    trace_width = int(row.fields.get("bytes", "1")) if row.fields.get("bytes", "1").isdigit() else 1
    return address < start + max(width, 1) and start < address + max(trace_width, 1)


def _trace_anchor(trace: TraceCall | None) -> tuple[int, int, str] | None:
    if trace is None:
        return None
    for row in trace.rows:
        address = _optional_hex(row.fields.get("address"))
        if address is None:
            continue
        width = int(row.fields["bytes"]) if row.fields.get("bytes", "").isdigit() else 1
        return address, max(width, 1), row.source
    return None


def _placement_span(record: PlacementRecord) -> str:
    return f"0x{record.address:016x}+0x{record.width:x}"


def _trace_candidates(calls: list[TraceCall], args: argparse.Namespace,
                      descriptor: DescriptorRecord | None) -> tuple[list[TraceCall], str]:
    if args.call is not None:
        selected = [call for call in calls if call.call == args.call]
        return selected, "selected by --call"
    if args.mesh86_key:
        selected = [call for call in calls if any(
            row.fields.get("mesh86", "").lower() == args.mesh86_key.lower() for row in call.rows
        )]
        if selected:
            return selected, "selected by mesh86 key"
        if descriptor is None:
            return [], "trace-call missing for the selected mesh86 key"
    if descriptor and descriptor.address is not None:
        width = descriptor.byte_count or 1
        selected = [call for call in calls if any(
            _row_mentions_address(row, descriptor.address, width) for row in call.rows
        )]
        if selected:
            return selected, "selected by guest address"
    elif args.address is not None:
        return [], "trace-call missing for the selected guest address"
    root_calls = [call for call in calls if _root_input_rows(call)]
    if len(root_calls) == 1:
        return root_calls, "unique root-srv call auto-selected"
    if root_calls:
        return [], f"trace-call ambiguous ({len(root_calls)} root-srv calls; pass --call)"
    return [], "trace-call missing (no root-srv trace row)"


def _choose_placement(descriptor: DescriptorRecord | None, trace: TraceCall | None,
                      placements: list[PlacementRecord]) -> tuple[PlacementRecord | None, list[str]]:
    address = descriptor.address if descriptor else None
    width = descriptor.byte_count if descriptor and descriptor.byte_count is not None else None
    source = descriptor.source if descriptor else trace.rows[0].source if trace and trace.rows else None
    if address is None:
        anchor = _trace_anchor(trace)
        if anchor is not None:
            address, width, source = anchor
    if address is None:
        return None, []
    need = max(width or 1, 1)
    successful = [item for item in placements if item.success]
    notes: list[str] = []
    source_key = _source_key(source) if source else None
    if source_key:
        same_file = [item for item in successful
                     if (item_key := _source_key(item.source)) is not None and item_key[0] == source_key[0]]
        eligible = [item for item in same_file
                    if (item_key := _source_key(item.source)) is not None and item_key[1] < source_key[1]]
        if not eligible:
            if same_file:
                notes.append("placement record follows the descriptor")
            elif successful:
                notes.append("placement is in another log file; temporal order is unknown")
            return None, notes
    else:
        eligible = successful

    # Exact-base preference applies only after temporal eligibility and full-range coverage.
    containing = [item for item in eligible if item.address <= address < item.address + item.width]
    covering = [item for item in containing if address + need <= item.address + item.width]
    if covering:
        exact = [item for item in covering if item.address == address]
        pool = exact or covering
        if len(pool) > 1:
            notes.append(f"placement-candidates={len(pool)}; latest temporally eligible full-cover selected")
        return pool[-1], notes

    partial = [item for item in containing if item not in covering]
    if partial:
        shown = ", ".join(_placement_span(item) for item in partial[:4])
        more = f" (+{len(partial) - 4} more)" if len(partial) > 4 else ""
        notes.append(f"partial-placement-matches={len(partial)} ({shown}{more}); none covers the full range")
    return None, notes


def _choose_trace_input(trace: TraceCall | None) -> tuple[TraceRow | None, list[str]]:
    if trace is None:
        return None, []
    inputs = _root_input_rows(trace)
    if not inputs:
        return None, []
    matched = [row for row in inputs if row.fields.get("lease") == "matched"]
    pool = matched or inputs
    selected = pool[-1]
    notes: list[str] = []
    writers = {row.fields.get("writer-submit") for row in pool}
    if len(writers) > 1:
        notes.append("trace input rows disagree on writer-submit")
    return selected, notes


def _correlate(descriptor: DescriptorRecord | None, trace: TraceCall | None,
               placements: list[PlacementRecord], trace_note: str | None = None) -> Correlation:
    placement, placement_notes = _choose_placement(descriptor, trace, placements)
    input_row, input_notes = _choose_trace_input(trace)
    missing: list[str] = []
    notes: list[str] = placement_notes + input_notes
    if trace_note and (trace is None or "auto-selected" in trace_note):
        notes.append(trace_note)
    if descriptor is None:
        missing.append("descriptor")
        if _trace_anchor(trace) is None:
            missing.append("guest-address/range")
    elif descriptor.address is None:
        missing.append("guest-address/range")
    elif descriptor.byte_count is None:
        missing.append("guest-range")
    if placement is None:
        missing.append("placement")
        missing.append("backing")
        if any(note.startswith("partial-placement-matches=") for note in placement_notes):
            missing.append("placement-coverage")
    if placement is not None and placement.backing is None:
        missing.append("backing")
    if trace is None:
        missing.append("trace-call")
    writer = None
    if input_row is not None:
        value = input_row.fields.get("writer-submit", "")
        if value.isdigit() and int(value) > 0:
            writer = int(value)
        else:
            missing.append("write-generation")
        if input_row.fields.get("range") == "unavailable":
            missing.append("trace-range")
    elif trace is None:
        missing.append("write-generation")
    else:
        missing.append("trace-input")
    if writer is None:
        missing.append("producer")
    order_rows = [row for row in (trace.rows if trace else [])
                  if row.fields.get("input") == "root-srv" and "order" in row.fields]
    order_row = order_rows[-1] if order_rows else None
    if input_row is not None and order_row is None:
        missing.append("fence-order")
    copy_rows = [row for row in (trace.rows if trace else [])
                 if row.fields.get("input") == "root-srv" and "copy-slot" in row.fields]
    matching_copy = [row for row in copy_rows if writer is not None and row.fields.get("submit") == str(writer)]
    copy_row = matching_copy[-1] if matching_copy else None
    if writer is not None and copy_row is None:
        missing.append("producer")
    submit_rows = [row for row in (trace.rows if trace else []) if row.fields.get("stage") == "submit"]
    submit_row = submit_rows[-1] if submit_rows else None
    if trace is not None and submit_row is None:
        missing.append("queue-consumer")
    elif submit_row is not None and submit_row.fields.get("outcome") != "forwarded":
        missing.append("forwarded-consumer")
    elif trace is None:
        missing.append("queue-consumer")
    if descriptor and input_row and input_row.fields.get("placement") and placement:
        trace_placement = input_row.fields["placement"]
        placement_alias = "alias" if placement.alias == "aliased" else "copy"
        if trace_placement not in ("unresolved", "ambiguous") and trace_placement != placement_alias:
            missing.append("placement-mismatch")
    anchor = _trace_anchor(trace)
    if descriptor and descriptor.address is not None and anchor is not None:
        width = descriptor.byte_count or 1
        if not (anchor[0] < descriptor.address + width and descriptor.address < anchor[0] + anchor[1]):
            missing.append("trace-address-mismatch")
    return Correlation(descriptor, trace, placement, input_row, copy_row, order_row, submit_row,
                       missing, notes)


def analyze(log_target: Path, *, mesh86_key: str | None = None, srv: int | None = None,
            stage: str | None = None, descriptor: tuple[int, int, int, int] | None = None,
            address: int | None = None, call: int | None = None, limit: int = 4) -> Report:
    evidence, files_scanned = _evidence_lines(log_target)
    descriptors: list[DescriptorRecord] = []
    placements: list[PlacementRecord] = []
    calls: dict[int, TraceCall] = {}
    for item in evidence:
        if match := RE_MATERIAL.match(item.text):
            descriptors.append(_descriptor_from_material(match, item.source))
            continue
        if match := RE_LINEAR_PLACEMENT.match(item.text):
            if (placement := _placement_from_match(match, item.source, True)) is not None:
                placements.append(placement)
            continue
        if match := RE_GENERIC_PLACEMENT.match(item.text):
            if (placement := _placement_from_match(match, item.source, False)) is not None:
                placements.append(placement)
            continue
        if match := RE_TRACE.match(item.text):
            number = int(match.group("call"))
            call_record = calls.setdefault(number, TraceCall(number))
            call_record.rows.append(TraceRow(item.source, _trace_fields(match.group("body"))))

    args = argparse.Namespace(mesh86_key=mesh86_key, srv=srv, stage=stage,
                              descriptor=descriptor, address=address, call=call)
    selected_descriptors = [record for record in descriptors if _descriptor_matches(record, args)]
    if descriptor is not None:
        matching = [record for record in selected_descriptors if record.words == descriptor]
        selected_descriptors = matching or [_descriptor_from_argument(
            descriptor, key=mesh86_key, stage=stage, srv=srv
        )]
    trace_list = sorted(calls.values(), key=lambda item: item.call)
    notes: list[str] = []
    correlations: list[Correlation] = []
    if selected_descriptors:
        if len(selected_descriptors) > limit:
            notes.append(f"descriptor matches truncated to {limit}")
        for record in selected_descriptors[:limit]:
            candidates, note = _trace_candidates(trace_list, args, record)
            trace = candidates[0] if len(candidates) == 1 else None
            correlations.append(_correlate(record, trace, placements, note))
    else:
        candidates, note = _trace_candidates(trace_list, args, None)
        if not candidates:
            notes.append(note)
        if len(candidates) > limit:
            notes.append(f"trace calls truncated to {limit}")
        for trace in candidates[:limit]:
            correlations.append(_correlate(None, trace, placements, note))
    return Report(files_scanned, selected_descriptors[:limit], trace_list, correlations, notes)


def _cell(value: object) -> str:
    return str(value).replace("|", "/").replace("\n", " ")


def _descriptor_text(record: DescriptorRecord | None) -> str:
    if record is None:
        return "missing"
    return ",".join(f"{word:08x}" for word in record.words)


def _range_text(record: DescriptorRecord | None) -> str:
    if record is None or record.address is None:
        return "missing"
    if record.byte_count is None:
        return f"0x{record.address:016x} +missing"
    return f"0x{record.address:016x} +{record.byte_count}"


def _guest_range_text(item: Correlation) -> str:
    if item.descriptor is not None and item.descriptor.address is not None:
        return _range_text(item.descriptor)
    anchor = _trace_anchor(item.trace)
    if anchor is None:
        return "missing"
    return f"0x{anchor[0]:016x} +{anchor[1]}"


def _guest_range_source(item: Correlation) -> str:
    if item.descriptor is not None and item.descriptor.address is not None:
        return "descriptor V#"
    anchor = _trace_anchor(item.trace)
    return anchor[2] if anchor is not None else "missing"


def _placement_text(record: PlacementRecord | None) -> str:
    if record is None:
        return "missing"
    return f"0x{record.address:016x} +0x{record.width:x} ({record.alias or 'alias unknown'})"


def _gpuva_text(record: PlacementRecord | None) -> str:
    if record is None or record.gpuva is None:
        return "missing"
    return f"0x{record.gpuva:016x}"


def _backing_text(record: PlacementRecord | None) -> str:
    if record is None or not record.backing:
        return "missing"
    return f"{record.backing} use={record.use}" if record.use else record.backing


def _writer_text(item: Correlation) -> str:
    if item.input_row is None:
        return "missing"
    placement = item.input_row.fields.get("placement", "missing")
    lease = item.input_row.fields.get("lease", "missing")
    writer = item.input_row.fields.get("writer-submit", "missing")
    fence = item.order_row.fields.get("fence-submit", "missing") if item.order_row else "missing"
    return (f"placement={placement} lease={lease} "
            f"writer-submit={writer}, fence-submit={fence}")


def _producer_text(item: Correlation) -> str:
    if item.copy_row is None:
        return "missing"
    fields = item.copy_row.fields
    return (f"queue={fields.get('queue', '?')} submit={fields.get('submit', '?')} "
            f"slot={fields.get('copy-slot', '?')} source={fields.get('source', '?')} "
            f"range={fields.get('range', '?')}")


def _consumer_text(item: Correlation) -> str:
    if item.submit_row is None:
        return "missing"
    fields = item.submit_row.fields
    return (f"queue={fields.get('queue', '?')} submit={fields.get('submit', '?')} "
            f"outcome={fields.get('outcome', '?')}")


def _missing_text(item: Correlation) -> str:
    return ", ".join(dict.fromkeys(item.missing)) or "none"


def format_report(report: Report) -> str:
    lines = ["# Mesh86 SRV trace correlation", "",
             f"- Log files scanned: `{report.files_scanned}`",
             f"- Descriptor matches: `{len(report.descriptors)}`",
             f"- Trace calls observed: `{len(report.trace_calls)}`"]
    lines.extend(f"- {note}" for note in report.notes)
    if not report.correlations:
        lines += ["", "_No matching Mesh86 descriptor or root-srv trace row was found._"]
        return "\n".join(lines) + "\n"
    for index, item in enumerate(report.correlations, 1):
        descriptor = item.descriptor
        if descriptor is not None:
            selection = (f"{descriptor.source} mesh86={descriptor.key or 'argument'} "
                         f"stage={descriptor.stage or '?'} "
                         f"srv=t{descriptor.srv if descriptor.srv is not None else '?'} "
                         f"root={descriptor.root if descriptor.root is not None else '?'}")
        elif item.trace is not None:
            selection = f"{item.trace.rows[0].source} call={item.trace.call} input=root-srv"
        else:
            selection = "missing"
        lines += ["", f"## Correlation {index}", "",
                  "| field | value | evidence |", "|---|---|---|",
                  f"| selection | `{_cell(selection)}` | `{_cell(descriptor.source if descriptor else 'trace')}` |",
                  f"| descriptor | `{_descriptor_text(descriptor)}` "
                  f"(`{descriptor.decoded_as if descriptor else 'missing'}`) | "
                  f"`{_cell(descriptor.source if descriptor else 'missing')}` |",
                  f"| trace call | `{item.trace.call if item.trace else 'missing'}` | "
                  f"`{_cell(item.trace.rows[0].source if item.trace and item.trace.rows else 'missing')}` |",
                  f"| guest range | `{_guest_range_text(item)}` | `{_cell(_guest_range_source(item))}` |",
                  f"| placement | `{_placement_text(item.placement)}` | "
                  f"`{_cell(item.placement.source if item.placement else 'missing')}` |",
                  f"| backing | `{_cell(_backing_text(item.placement))}` | "
                  f"`{_cell(item.placement.source if item.placement else 'missing')}` |",
                  f"| GPU virtual address | `{_gpuva_text(item.placement)}` | "
                  f"`{_cell(item.placement.source if item.placement else 'missing')}` |",
                  f"| write generation | `{_cell(_writer_text(item))}` | "
                  f"`{_cell(item.input_row.source if item.input_row else 'missing')}` |",
                  f"| producer | `{_cell(_producer_text(item))}` | "
                  f"`{_cell(item.copy_row.source if item.copy_row else 'missing')}` |",
                  f"| consumer | `{_cell(_consumer_text(item))}` | "
                  f"`{_cell(item.submit_row.source if item.submit_row else 'missing')}` |",
                  f"| missing fields | `{_cell(_missing_text(item))}` | - |"]
        if item.notes:
            lines.append(f"| notes | `{_cell('; '.join(item.notes))}` | - |")
    return "\n".join(lines) + "\n"


def _normalize_srv(text: str) -> int:
    value = text[1:] if text.lower().startswith("t") else text
    if not value.isdigit():
        raise ValueError("--srv must be a register number such as 20 or t20")
    return int(value)


def _parse_address(text: str) -> int:
    try:
        value = int(text, 0)
    except ValueError as exc:
        raise ValueError("--address must be a decimal or 0x-prefixed integer") from exc
    if value < 0:
        raise ValueError("--address must be non-negative")
    return value


def _validate_args(args: argparse.Namespace) -> None:
    if not args.log.exists():
        raise FileNotFoundError(f"log path not found: {args.log}")
    if not (args.log.is_file() or args.log.is_dir()):
        raise ValueError(f"log path must be a regular file or directory: {args.log}")
    if args.mesh86_key is not None and re.fullmatch(r"[0-9a-fA-F]{16}", args.mesh86_key) is None:
        raise ValueError("--mesh86-key must be exactly 16 hexadecimal digits")
    if args.call is not None and args.call < 1:
        raise ValueError("--call must be at least 1")
    if args.limit < 1 or args.limit > 32:
        raise ValueError("--limit must be between 1 and 32")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Correlate Mesh86 descriptor, placement, write and queue evidence from existing logs."
    )
    parser.add_argument("log", type=Path, help="startup log directory or single log file")
    parser.add_argument("--mesh86-key", help="16-hex Mesh86 cache key")
    parser.add_argument("--srv", help="SRV register such as t20")
    parser.add_argument("--stage", choices=("mesh", "pixel"), help="Mesh86 stage")
    parser.add_argument("--descriptor", help="guest descriptor words D0,D1,D2,D3")
    parser.add_argument("--address", help="guest address inside the selected descriptor range")
    parser.add_argument("--call", type=int, help="one-based X2W_MESH86_WRITER_TRACE call")
    parser.add_argument("--limit", type=int, default=4, help="maximum correlations to print (1-32)")
    args = parser.parse_args(argv)
    try:
        _validate_args(args)
        descriptor = _parse_descriptor_arg(args.descriptor) if args.descriptor else None
        srv = _normalize_srv(args.srv) if args.srv else None
        address = _parse_address(args.address) if args.address else None
        report = analyze(args.log, mesh86_key=args.mesh86_key, srv=srv, stage=args.stage,
                         descriptor=descriptor, address=address, call=args.call, limit=args.limit)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    print(format_report(report), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

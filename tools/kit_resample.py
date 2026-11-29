#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2024-2026 FLAM Contributors
"""
kit_resample.py — derive a sample-rate variant of a FlamKit kit, offline, once,
at the highest quality available.

The native-rate kit stays the master. This tool writes a complete sibling kit
(same relative layout, same kit files apart from the informational top-level
`sampleRate` key, licence/attribution files copied, plus a provenance manifest
`flamkit-variant.json`) whose samples are resampled to the target rate. Publish
both; the plugin (or the user) picks the variant that matches the session rate.
Runbook: docs/kit-sample-rate-variants.md.

USAGE:
  # Plan only (nothing is written)
  python3 tools/kit_resample.py convert Resources/Kits/muldjord-kit --rate 48000 --dry-run

  # Convert (writes Resources/Kits/muldjord-kit-48k/ unless -o is given).
  # Re-running the same command resumes: valid outputs are skipped.
  python3 tools/kit_resample.py convert Resources/Kits/muldjord-kit --rate 48000 --jobs 6

  # Re-run only the verification pass on an existing variant
  python3 tools/kit_resample.py verify Resources/Kits/muldjord-kit-48k

  # Objective quality report: converter response + round-trip null on real files
  python3 tools/kit_resample.py measure Resources/Kits/muldjord-kit Resources/Kits/muldjord-kit-48k

DEPENDENCIES:
  Python 3.10+ standard library and ffmpeg on PATH. No numpy and no PyYAML:
  kit files are scanned and edited line by line, so comments, key order,
  unknown keys (e.g. formatVersion) and formatting survive byte for byte.
  (If PyYAML happens to be installed it is used to cross-check the scan.)

RESAMPLER:
  ffmpeg's libswresample driving libsoxr at 33-bit precision with the
  Chebyshev passband / high-precision clock option
  (aresample=resampler=soxr:precision=33:cheby=1), in double precision end
  to end, linear phase and delay-compensated (no time shift). If this ffmpeg
  has no soxr the tool falls back to swresample's own windowed-sinc filter at
  its strongest settings, warns loudly and records the engine in the manifest.

LEVELS, CLIPPING AND DITHER (one policy per kit, recorded in the manifest):
  * Float output (32/64-bit): no gain, no dither. Inter-sample peaks that land
    above 0 dBFS after resampling are stored losslessly (float does not clip)
    and reported, so the variant is level-identical to the master.
  * Integer output: the post-resample peak of every file is measured in double
    precision before quantisation. If any file would reach full scale, ONE
    kit-wide gain (rounded down to a 0.001 dB step) is applied to every sample
    of every file, so relative levels between samples and channels do not
    change; it is recorded as kitGainDb. `--overshoot fail` refuses instead.
  * 24/32-bit integer: no dither; requantisation rounds to nearest (error
    <= 1/2 LSB, about -144 dBFS at 24 bit), tens of dB below the recorded noise
    floor of any real kit, which already decorrelates the error. TPDF would only
    add noise. (ffmpeg's s24 encoder truncates; the tool adds half an LSB first
    so truncation becomes rounding.)
  * 16-bit / 8-bit integer: TPDF (triangular) dither.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import dataclasses
import fnmatch
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
from array import array
from pathlib import Path, PurePosixPath

TOOL_VERSION = "1.0"
VARIANT_MANIFEST = "flamkit-variant.json"
MANIFEST_KIND = "flamkit-sample-rate-variant"
# Written into the RIFF INFO comment (ICMT) of every processed WAV, so a derived
# sample is recognisable even after it is separated from its manifest.
DERIVED_TAG = "FlamKit derived sample-rate variant"

SOXR_ARGS = "resampler=soxr:precision=33:cheby=1"
# Strongest swresample settings: long Kaiser-windowed sinc, exact rational
# polyphase. Clearly inferior to soxr; only used when soxr is missing.
SWR_ARGS = ("resampler=swr:filter_size=256:phase_shift=14:linear_interp=1:"
            "exact_rational=1:cutoff=0.97:filter_type=kaiser:kaiser_beta=12")

# Root-level documents copied into every variant (case-insensitive globs).
DOC_PATTERNS = ("license*", "licence*", "copying*", "attribution*", "notice*",
                "credits*", "authors*", "readme*")
KIT_FILE_PATTERNS = ("flamkit*.yaml", "flamkit*.yml", "flamkit*.json")
INT_HEADROOM_LSB = 4  # see int_ceiling()


class KitError(Exception):
    """A problem with the kit or the request that stops the run."""


# =============================================================================
# Kit definition scanning / editing (line based, format preserving)
# =============================================================================

def read_text_exact(path: Path) -> str:
    """Read text without newline translation so a rewrite is byte-identical."""
    with open(path, encoding="utf-8", newline="") as f:
        return f.read()


def _parse_scalar(rest: str, flow: bool) -> str | None:
    """Parse the YAML scalar at the start of `rest` (after `key:`)."""
    rest = rest.lstrip()
    if not rest:
        return None
    q = rest[0]
    if q == '"':
        i, out = 1, []
        while i < len(rest):
            c = rest[i]
            if c == "\\" and i + 1 < len(rest):
                nxt = rest[i + 1]
                out.append({"n": "\n", "t": "\t", '"': '"', "\\": "\\", "/": "/"}.get(nxt, "\\" + nxt))
                i += 2
                continue
            if c == '"':
                return "".join(out)
            out.append(c)
            i += 1
        raise KitError(f"unterminated double-quoted scalar: {rest!r}")
    if q == "'":
        i, out = 1, []
        while i < len(rest):
            if rest[i] == "'":
                if rest[i + 1:i + 2] == "'":
                    out.append("'")
                    i += 2
                    continue
                return "".join(out)
            out.append(rest[i])
            i += 1
        raise KitError(f"unterminated single-quoted scalar: {rest!r}")
    if q in "|>&*!":
        raise KitError(f"unsupported YAML construct for a path value: {rest!r}")
    m = re.search(r"\s#", rest)
    value = rest[:m.start()] if m else rest
    if flow:
        value = re.split(r"[,}\]]", value, maxsplit=1)[0]
    return value.strip() or None


def _scan_yaml_key(text: str, key: str) -> list[str]:
    # A quoted key must close with the same quote, so `'sampleFile: x'` (a
    # string value that merely contains the key) does not match.
    k = re.escape(key)
    rx = re.compile(r'''(^|[\s{,])(?:(["'])''' + k + r'''\2|''' + k + r''')\s*:(?=\s|$)''')
    found = []
    for line in text.splitlines():
        if line.lstrip().startswith("#"):
            continue
        for m in rx.finditer(line):
            prefix = line[:m.start()]
            # Ignore matches inside a trailing comment or a quoted string.
            if "#" in prefix and re.search(r"(^|\s)#", prefix):
                continue
            if prefix.count('"') % 2 or prefix.count("'") % 2:
                continue
            flow = "{" in prefix or "[" in prefix
            value = _parse_scalar(line[m.end():], flow)
            if value:
                found.append(value)
    return found


def _walk(node, key: str, out: list[str]) -> None:
    if isinstance(node, dict):
        for k, v in node.items():
            if k == key and isinstance(v, str):
                out.append(v)
            else:
                _walk(v, key, out)
    elif isinstance(node, list):
        for v in node:
            _walk(v, key, out)


def scan_kit_refs(kit_file: Path) -> dict[str, list[str]]:
    """Return {'sampleFile': [...], 'coverImage': [...]} (first-seen order, deduplicated)."""
    text = read_text_exact(kit_file)
    refs: dict[str, list[str]] = {}
    keys = ("sampleFile", "coverImage")
    if kit_file.suffix.lower() == ".json":
        doc = json.loads(text)
        for key in keys:
            found: list[str] = []
            _walk(doc, key, found)
            refs[key] = list(dict.fromkeys(found))
        return refs
    for key in keys:
        refs[key] = list(dict.fromkeys(_scan_yaml_key(text, key)))
    try:  # optional cross-check against a real YAML parser
        import yaml  # type: ignore
    except ImportError:
        return refs
    doc = yaml.safe_load(text)
    for key in keys:
        found = []
        _walk(doc, key, found)
        if set(found) != set(refs[key]):
            raise KitError(f"{kit_file.name}: line scan of '{key}' disagrees with PyYAML "
                           f"({len(refs[key])} vs {len(set(found))} paths); simplify the YAML")
    return refs


_TOP_KEY_RX = re.compile(r'''^["']?([A-Za-z_][\w-]*)["']?\s*:(?=\s|$)''')
_TOP_SR_RX = re.compile(r'''^(["']?sampleRate["']?\s*:[ \t]*)([^#\r\n]*?)([ \t]*(?:#.*)?)$''')


def set_sample_rate_text(text: str, rate: int, is_json: bool) -> tuple[str, str]:
    """Return (new_text, description) with the top-level sampleRate set to `rate`.

    Only that one value is touched (or one line inserted); everything else is
    byte-identical.
    """
    rate_s = str(int(rate))
    if is_json:
        rx = re.compile(r'("sampleRate"\s*:\s*)(-?[0-9.eE+]+)')
        hits = list(rx.finditer(text))
        if len(hits) > 1:
            raise KitError("JSON kit file has several sampleRate keys; edit it by hand")
        if hits:
            m = hits[0]
            return (text[:m.start(2)] + rate_s + text[m.end(2):],
                    f"sampleRate {m.group(2)} -> {rate_s}")
        brace = text.find("{")
        if brace < 0:
            raise KitError("JSON kit file has no top-level object")
        nl = text.find("\n", brace)
        if nl >= 0:
            indent = re.match(r"[ \t]*", text[nl + 1:]).group(0) or "  "
            return (text[:brace + 1] + f'\n{indent}"sampleRate": {rate_s},' + text[brace + 1:],
                    f"inserted sampleRate {rate_s}")
        return (text[:brace + 1] + f' "sampleRate": {rate_s},' + text[brace + 1:],
                f"inserted sampleRate {rate_s}")

    lines = text.splitlines(keepends=True)
    top: list[tuple[int, str]] = []
    for i, line in enumerate(lines):
        if not line or line[0] in " \t#-\r\n" or line.startswith(("---", "...")):
            continue
        m = _TOP_KEY_RX.match(line.lstrip("﻿"))
        if m:
            top.append((i, m.group(1)))
    for i, key in top:
        if key == "sampleRate":
            body = lines[i].rstrip("\r\n")
            eol = lines[i][len(body):]
            m = _TOP_SR_RX.match(body)
            if not m:
                raise KitError(f"cannot parse the sampleRate line: {body!r}")
            old = m.group(2).strip()
            lines[i] = m.group(1) + rate_s + m.group(3) + eol
            return "".join(lines), f"sampleRate {old or '(empty)'} -> {rate_s}"
    eol = "\r\n" if "\r\n" in text else "\n"
    keys = [k for _, k in top]
    if "version" in keys:
        idx = keys.index("version")
        at = top[idx + 1][0] if idx + 1 < len(top) else len(lines)
        # Keep comment / blank lines that introduce the next key attached to it.
        while at > top[idx][0] + 1 and (lines[at - 1].lstrip().startswith("#")
                                        or not lines[at - 1].strip()):
            at -= 1
    elif top:
        at = top[0][0]
    else:
        at = len(lines)
    if at == len(lines) and lines and not lines[-1].endswith(("\n", "\r")):
        lines[-1] += eol
    lines.insert(at, f"sampleRate: {rate_s}{eol}")
    return "".join(lines), f"inserted sampleRate {rate_s}"


def read_top_level_sample_rate(kit_file: Path) -> int | None:
    text = read_text_exact(kit_file)
    if kit_file.suffix.lower() == ".json":
        try:
            v = json.loads(text).get("sampleRate")
            return int(v) if v is not None else None
        except (ValueError, TypeError, AttributeError):
            return None
    for line in text.splitlines():
        if line[:1] in (" ", "\t"):
            continue
        m = _TOP_SR_RX.match(line)
        if m:
            try:
                return int(float(_parse_scalar(m.group(2), False) or "nan"))
            except ValueError:
                return None
    return None


def read_kit_name(kit_file: Path) -> str:
    text = read_text_exact(kit_file)
    if kit_file.suffix.lower() == ".json":
        try:
            return str(json.loads(text).get("name") or kit_file.parent.name)
        except ValueError:
            return kit_file.parent.name
    for line in text.splitlines():
        m = re.match(r'''^["']?name["']?\s*:(.*)$''', line)
        if m:
            return _parse_scalar(m.group(1), False) or kit_file.parent.name
    return kit_file.parent.name


def safe_relpath(ref: str) -> PurePosixPath:
    """Validate a kit-relative path from a kit file; reject escapes and absolutes."""
    norm = ref.replace("\\", "/")
    if norm.startswith("/") or re.match(r"^[A-Za-z]:", norm):
        raise KitError(f"absolute sample path cannot be relocated into a variant: {ref}")
    parts: list[str] = []
    for part in norm.split("/"):
        if part in ("", "."):
            continue
        if part == "..":
            if not parts:
                raise KitError(f"sample path escapes the kit directory: {ref}")
            parts.pop()
        else:
            parts.append(part)
    if not parts:
        raise KitError(f"empty sample path: {ref!r}")
    return PurePosixPath(*parts)


def kit_path(root: Path, rel: str | PurePosixPath) -> Path:
    return root.joinpath(*PurePosixPath(rel).parts)


def require_inside(kit_dir: Path, path: Path, what: str) -> Path:
    """Return `path`, refusing it if it resolves (through a symlink) outside `kit_dir`,
    so a third-party kit cannot pull an arbitrary local file into a variant or archive."""
    real = path.resolve()
    if kit_dir.resolve() not in real.parents:
        raise KitError(f"{what} {path} resolves outside the kit directory (to {real}); "
                       "copy the file into the kit instead of linking to it")
    return path


def find_kit_files(kit_dir: Path) -> list[Path]:
    return [c for c in sorted(kit_dir.iterdir())
            if c.is_file() and any(fnmatch.fnmatch(c.name.lower(), p) for p in KIT_FILE_PATTERNS)]


def find_doc_files(kit_dir: Path) -> list[Path]:
    return [c for c in sorted(kit_dir.iterdir())
            if c.is_file() and any(fnmatch.fnmatch(c.name.lower(), p) for p in DOC_PATTERNS)]


def rate_label(rate: int) -> str:
    return f"{rate // 1000}k" if rate % 1000 == 0 else f"{rate / 1000:g}k"


# =============================================================================
# WAV header parsing (RIFF / RF64, PCM / IEEE float / WAVE_FORMAT_EXTENSIBLE)
# =============================================================================

@dataclasses.dataclass
class WavInfo:
    fmt: str            # "pcm" or "float"
    bits: int           # container bits per sample
    valid_bits: int
    channels: int
    rate: int
    frames: int
    block_align: int
    data_offset: int
    data_size: int
    extensible: bool
    channel_mask: int
    comment: str

    @property
    def is_derived(self) -> bool:
        return DERIVED_TAG in self.comment

    @property
    def sample_format(self) -> str:
        return f"{'float' if self.fmt == 'float' else 'int'}{self.bits}"

    def describe(self) -> str:
        return f"{self.channels}ch {self.rate} Hz {self.sample_format}"


def read_wav_info(path: Path) -> WavInfo:
    size = path.stat().st_size
    with open(path, "rb") as f:
        head = f.read(12)
        if len(head) < 12 or head[8:12] != b"WAVE" or head[:4] not in (b"RIFF", b"RF64", b"BW64"):
            raise KitError(f"not a RIFF/WAVE file: {path}")
        rf64 = head[:4] != b"RIFF"
        ds64_data = None
        fmt = None
        data_offset = data_size = None
        comment = ""
        pos = 12
        while pos + 8 <= size:
            f.seek(pos)
            ck = f.read(8)
            cid, csize = ck[:4], struct.unpack("<I", ck[4:])[0]
            body = pos + 8
            if cid == b"ds64":
                raw = f.read(min(csize, 28))
                if len(raw) >= 16:
                    ds64_data = struct.unpack("<Q", raw[8:16])[0]
            elif cid == b"fmt ":
                raw = f.read(min(csize, 40))
                if len(raw) < 16:
                    raise KitError(f"truncated fmt chunk: {path}")
                tag, ch, sr, _abps, align, bits = struct.unpack("<HHIIHH", raw[:16])
                valid, mask, ext = bits, 0, False
                if tag == 0xFFFE and len(raw) >= 40:
                    ext = True
                    valid, mask = struct.unpack("<HI", raw[18:24])
                    tag = struct.unpack("<H", raw[24:26])[0]
                fmt = (tag, ch, sr, align, bits, valid or bits, mask, ext)
            elif cid == b"LIST":
                raw = f.read(min(csize, 1 << 16))
                if raw[:4] == b"INFO":
                    q = 4
                    while q + 8 <= len(raw):
                        sid, ssize = raw[q:q + 4], struct.unpack("<I", raw[q + 4:q + 8])[0]
                        if sid == b"ICMT":
                            comment = raw[q + 8:q + 8 + ssize].split(b"\0")[0].decode("utf-8", "replace")
                        q += 8 + ssize + (ssize & 1)
            elif cid == b"data":
                data_offset = body
                data_size = ds64_data if (rf64 and csize == 0xFFFFFFFF and ds64_data) else csize
                if data_offset + data_size > size:
                    raise KitError(f"truncated WAV data ({data_offset + data_size} > {size} bytes): {path}")
                csize = data_size
            pos = body + csize + (csize & 1)
    if fmt is None or data_offset is None:
        raise KitError(f"WAV has no fmt/data chunk: {path}")
    tag, ch, sr, align, bits, valid, mask, ext = fmt
    kind = {1: "pcm", 3: "float"}.get(tag)
    if kind is None:
        raise KitError(f"unsupported WAV format tag 0x{tag:04x} (PCM and IEEE float only): {path}")
    if ch < 1 or sr < 1 or align < 1:
        raise KitError(f"invalid WAV header: {path}")
    return WavInfo(kind, bits, valid, ch, sr, data_size // align, align, data_offset,
                   data_size, ext, mask, comment)


def output_codec(info: WavInfo) -> tuple[str, str]:
    """(ffmpeg encoder, requantisation policy) that preserves the sample format."""
    table = {
        "float32": ("pcm_f32le", "float32: no dither"),
        "float64": ("pcm_f64le", "float64: no dither"),
        "int16": ("pcm_s16le", "int16: TPDF dither"),
        "int24": ("pcm_s24le", "int24: round to nearest, no dither"),
        "int32": ("pcm_s32le", "int32: round to nearest, no dither"),
        "int8": ("pcm_u8", "int8: TPDF dither"),
    }
    if info.sample_format not in table:
        raise KitError(f"unsupported sample format {info.describe()}")
    return table[info.sample_format]


def int_ceiling(bits: int) -> float:
    """Largest absolute pre-quantisation peak allowed for a `bits` integer output.

    INT_HEADROOM_LSB LSBs below full scale cover the measurement resolution
    (astats reports peaks to 1e-6 dB, about 1/2 LSB at 24 bit), rounding
    (1/2 LSB) and TPDF dither (1 LSB), so no sample can land on a full-scale
    code. At 24 bit that is 0.000002 dB of headroom.
    """
    return 1.0 - INT_HEADROOM_LSB / float(1 << (bits - 1))


# =============================================================================
# ffmpeg helpers
# =============================================================================

def _run(cmd: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, errors="replace")


def ffmpeg_version() -> str:
    try:
        out = _run(["ffmpeg", "-hide_banner", "-version"]).stdout.splitlines()
    except FileNotFoundError:
        raise KitError("ffmpeg not found on PATH") from None
    return out[0].strip() if out else "ffmpeg (unknown version)"


_RESAMPLER_OK: dict[str, bool] = {}


def resampler_available(args: str) -> bool:
    if args not in _RESAMPLER_OK:
        try:
            r = _run(["ffmpeg", "-hide_banner", "-nostdin", "-v", "error", "-f", "lavfi",
                      "-i", "anullsrc=r=44100:cl=mono", "-t", "0.01",
                      "-af", f"aresample=48000:{args}", "-f", "null", "-"])
        except FileNotFoundError:
            raise KitError("ffmpeg not found on PATH") from None
        _RESAMPLER_OK[args] = r.returncode == 0
    return _RESAMPLER_OK[args]


def choose_resampler(name: str) -> tuple[str, str]:
    """Return (engine, aresample option string)."""
    if name in ("auto", "soxr"):
        if resampler_available(SOXR_ARGS):
            return "soxr", SOXR_ARGS
        if name == "soxr":
            raise KitError("this ffmpeg build has no libsoxr (aresample resampler=soxr failed)")
        print("WARNING: ffmpeg has no libsoxr; FALLING BACK to swresample, which is lower "
              "quality. Use an ffmpeg built with --enable-libsoxr for release variants.",
              file=sys.stderr)
    if not resampler_available(SWR_ARGS):
        raise KitError("ffmpeg aresample is not usable")
    return "swr", SWR_ARGS


_STAT_RX = re.compile(r"\]\s+(Peak level dB|Number of samples|Number of NaNs|Number of Infs|"
                      r"RMS level dB):\s*(\S+)")
ASTATS = ("astats=metadata=0:measure_perchannel=none:"
          "measure_overall=Peak_level+Number_of_samples+Number_of_NaNs+Number_of_Infs")


def parse_astats(stderr: str) -> dict[str, float]:
    stats: dict[str, float] = {}
    for m in _STAT_RX.finditer(stderr):
        try:
            stats[m.group(1)] = float(m.group(2))
        except ValueError:
            stats[m.group(1)] = float("nan")
    return stats


def db_to_lin(db: float) -> float:
    return 0.0 if db == float("-inf") else 10.0 ** (db / 20.0)


def lin_to_db(x: float) -> float:
    return 20.0 * math.log10(x) if x > 0 else float("-inf")


def build_filter(resample: bool, target_rate: int, resampler_args: str, gain: float,
                 codec: str, float_grid_bits: int | None = None) -> str:
    chain = ["aformat=sample_fmts=dblp"]
    if resample:
        # Pin double precision on BOTH sides of the resampler. Otherwise ffmpeg's
        # format negotiation may hand it an integer output format, which clips
        # overshoot before it can be measured.
        chain += [f"aresample={target_rate}:{resampler_args}", "aformat=sample_fmts=dblp"]
    if gain != 1.0:
        chain.append(f"volume={gain:.17g}:precision=double")
    chain.append(ASTATS)  # true pre-quantisation peak, double precision
    if codec == "pcm_s24le":
        # The s24 encoder keeps the top 24 bits of an s32 sample (floor). Adding
        # half a 24-bit LSB first turns that into round-to-nearest (unbiased).
        chain.append("aeval=val(ch)+5.9604644775390625e-08:c=same")
    elif codec in ("pcm_s16le", "pcm_u8"):
        chain.append(f"aresample=osf={'s16' if codec == 'pcm_s16le' else 'u8'}:"
                     f"dither_method=triangular")
    elif codec in ("pcm_f32le", "pcm_f64le") and float_grid_bits:
        # Opt-in (--float-grid-bits): round float samples to the k/2^(bits-1)
        # grid, the same 1/2-LSB error as an integer output of that depth. The
        # low mantissa bits become zeros again, which deflate compresses (see
        # docs/kit-sample-rate-variants.md for measured sizes).
        scale = float(1 << (float_grid_bits - 1))
        chain.append(f"aeval=round(val(ch)*{scale:.1f})/{scale:.1f}:c=same")
    return ",".join(chain)


# =============================================================================
# Planning
# =============================================================================

@dataclasses.dataclass
class FileJob:
    rel: str
    src: Path
    dst: Path
    info: WavInfo
    resample: bool
    codec: str
    requant: str
    expected_frames: int

    @property
    def is_int(self) -> bool:
        return self.info.fmt == "pcm"

    def action(self, gain: float) -> str:
        if self.resample:
            return "resample"
        return "gain" if gain != 1.0 else "copy"


@dataclasses.dataclass
class Plan:
    kit_dir: Path
    out_dir: Path
    rate: int
    kit_files: list[Path]
    kit_name: str
    docs: list[Path]
    extras: list[tuple[Path, Path]]       # (src, dst) verbatim copies
    jobs: list[FileJob]
    source_rates: list[int]
    resampler_engine: str
    resampler_args: str
    float_grid_bits: int | None = None


def expected_frames(frames: int, src_rate: int, dst_rate: int) -> int:
    return int(math.floor(frames * dst_rate / src_rate + 0.5))


def resolve_kit_input(path: Path) -> tuple[Path, list[Path]]:
    path = path.resolve()
    if path.is_file():
        return path.parent, [path]
    if not path.is_dir():
        raise KitError(f"no such kit directory or file: {path}")
    files = find_kit_files(path)
    if not files:
        raise KitError(f"no flamkit*.yaml / flamkit*.json in {path}")
    return path, files


def check_not_derived(kit_dir: Path, infos: dict[str, WavInfo], allow: bool) -> list[str]:
    reasons = []
    manifest = kit_dir / VARIANT_MANIFEST
    if manifest.exists():
        try:
            doc = json.loads(manifest.read_text(encoding="utf-8"))
            if doc.get("derived"):
                reasons.append(f"{manifest.name} marks this kit as a derived "
                               f"{doc.get('sampleRate')} Hz variant")
        except ValueError:
            reasons.append(f"{manifest.name} is present (unreadable)")
    tagged = [rel for rel, info in infos.items() if info.is_derived]
    if tagged:
        reasons.append(f"{len(tagged)} sample(s) carry the '{DERIVED_TAG}' tag (e.g. {tagged[0]})")
    if reasons and not allow:
        raise KitError("refusing to use a derived variant as the source. Only the native-rate "
                       "master should be resampled (each further conversion band-limits and "
                       "adds error):\n  - " + "\n  - ".join(reasons) +
                       "\nPass --allow-derived-source to override.")
    if reasons:
        print("WARNING: SOURCE IS A DERIVED VARIANT (--allow-derived-source):\n  - " +
              "\n  - ".join(reasons), file=sys.stderr)
    return reasons


def make_plan(kit_input: Path, rate: int, out_dir: Path | None, includes: list[str],
              resampler: str, allow_derived: bool, probe_resampler: bool = True,
              float_grid_bits: int | None = None) -> tuple[Plan, list[str]]:
    kit_dir, kit_files = resolve_kit_input(kit_input)
    warnings: list[str] = []
    if not 8000 <= rate <= 768000:
        raise KitError(f"implausible target rate {rate}")
    if float_grid_bits is not None and not 16 <= float_grid_bits <= 24:
        raise KitError("--float-grid-bits must be between 16 and 24")
    if out_dir is None:
        out_dir = kit_dir.parent / f"{kit_dir.name}-{rate_label(rate)}"
    out_dir = out_dir.resolve()
    if out_dir == kit_dir or kit_dir in out_dir.parents or out_dir in kit_dir.parents:
        raise KitError("the output directory must not be, contain, or sit inside the kit directory")

    samples: dict[str, Path] = {}
    covers: dict[str, Path] = {}
    for kf in kit_files:
        refs = scan_kit_refs(require_inside(kit_dir, kf, "kit file"))
        for ref in refs["sampleFile"]:
            rel = str(safe_relpath(ref))
            samples.setdefault(rel, require_inside(kit_dir, kit_path(kit_dir, rel), "sample"))
        for ref in refs["coverImage"]:
            rel = str(safe_relpath(ref))
            covers.setdefault(rel, require_inside(kit_dir, kit_path(kit_dir, rel), "coverImage"))
    if not samples:
        raise KitError("the kit file(s) reference no samples")
    missing = [rel for rel, p in samples.items() if not p.is_file()]
    if missing:
        raise KitError(f"{len(missing)} referenced sample(s) are missing, e.g. " + ", ".join(missing[:5]))
    non_wav = [rel for rel in samples if not rel.lower().endswith((".wav", ".wave"))]
    if non_wav:
        raise KitError("only WAV samples are supported (kit standard); found e.g. " + ", ".join(non_wav[:5]))

    infos = {rel: read_wav_info(p) for rel, p in samples.items()}
    check_not_derived(kit_dir, infos, allow_derived)
    engine, args = choose_resampler(resampler) if probe_resampler else ("(not probed)", SOXR_ARGS)

    jobs = []
    for rel, src in samples.items():
        info = infos[rel]
        codec, requant = output_codec(info)
        if info.fmt == "float" and float_grid_bits:
            requant = f"{info.sample_format}: rounded to the {float_grid_bits}-bit grid, no dither"
        jobs.append(FileJob(rel, src, kit_path(out_dir, rel), info, info.rate != rate, codec,
                            requant, expected_frames(info.frames, info.rate, rate)))
    source_rates = sorted({j.info.rate for j in jobs})
    if not any(j.resample for j in jobs):
        warnings.append(f"every sample is already {rate} Hz; the variant will be a plain copy")
    if len(source_rates) > 1:
        warnings.append(f"kit mixes sample rates {source_rates}")
    for kf in kit_files:
        sr = read_top_level_sample_rate(kf)
        if sr is not None and sr not in source_rates:
            warnings.append(f"{kf.name} declares sampleRate {sr} but its samples are {source_rates}")

    extras: list[tuple[Path, Path]] = []
    for rel, p in covers.items():
        if p.is_file():
            extras.append((p, kit_path(out_dir, rel)))
        else:
            warnings.append(f"coverImage {rel} not found; not copied")
    for pattern in includes:
        hits = sorted(kit_dir.glob(pattern))
        if not hits:
            warnings.append(f"--include {pattern!r} matched nothing")
        for p in hits:
            if p.is_file():
                extras.append((require_inside(kit_dir, p, "--include file"), out_dir / p.relative_to(kit_dir)))
    kit_file_set = {kf.resolve() for kf in kit_files}
    docs = [require_inside(kit_dir, d, "doc file") for d in find_doc_files(kit_dir)
            if d.resolve() not in kit_file_set]
    return Plan(kit_dir, out_dir, rate, kit_files, read_kit_name(kit_files[0]), docs, extras,
                jobs, source_rates, engine, args, float_grid_bits), warnings


# =============================================================================
# Conversion
# =============================================================================

def settings_key(job: FileJob, plan: Plan) -> str:
    parts = [TOOL_VERSION, str(plan.rate), job.codec, job.requant]
    if job.resample:
        parts.append(plan.resampler_args)
    return "|".join(parts)


def src_fingerprint(path: Path) -> dict:
    st = path.stat()
    return {"size": st.st_size, "mtimeNs": st.st_mtime_ns}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def convert_one(job: FileJob, plan: Plan, gain: float) -> dict:
    """Process one sample and return its manifest record. Raises KitError on failure."""
    job.dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = job.dst.with_name(f"{job.dst.name}.partial-{os.getpid()}-{threading.get_ident()}")
    t0 = time.monotonic()
    action = job.action(gain)
    peak = None
    try:
        if action == "copy":
            shutil.copyfile(job.src, tmp)
            if sha256_file(job.src) != sha256_file(tmp):
                raise KitError(f"copy mismatch for {job.rel}")
            out_frames = job.info.frames
        else:
            comment = (f"{DERIVED_TAG}: {job.info.rate} -> {plan.rate} Hz, "
                       f"{plan.resampler_engine} ({plan.resampler_args}), "
                       f"gain {lin_to_db(gain):+.3f} dB, kit_resample.py {TOOL_VERSION}")
            cmd = ["ffmpeg", "-hide_banner", "-nostdin", "-nostats", "-v", "info",
                   "-threads", "1", "-filter_threads", "1",
                   "-i", str(job.src), "-map", "0:a:0",
                   "-af", build_filter(job.resample, plan.rate, plan.resampler_args, gain, job.codec,
                                       plan.float_grid_bits),
                   "-c:a", job.codec, "-fflags", "+bitexact", "-flags:a", "+bitexact",
                   "-metadata", f"comment={comment}", "-rf64", "auto", "-f", "wav", "-y", str(tmp)]
            r = _run(cmd)
            if r.returncode != 0:
                raise KitError(f"ffmpeg failed on {job.rel}:\n" +
                               "\n".join(r.stderr.strip().splitlines()[-5:]))
            stats = parse_astats(r.stderr)
            if "Peak level dB" not in stats:
                raise KitError(f"could not read the peak measurement for {job.rel}")
            if stats.get("Number of NaNs", 0) or stats.get("Number of Infs", 0):
                raise KitError(f"NaN/Inf samples produced for {job.rel}")
            peak = db_to_lin(stats["Peak level dB"])
            out = read_wav_info(tmp)
            out_frames = out.frames
            if out.channels != job.info.channels or out.sample_format != job.info.sample_format:
                raise KitError(f"channel count or sample format changed for {job.rel}")
        os.replace(tmp, job.dst)
        rec = {
            "action": action,
            "settings": settings_key(job, plan),
            "src": src_fingerprint(job.src),
            "srcRate": job.info.rate,
            "srcFrames": job.info.frames,
            "channels": job.info.channels,
            "sampleFormat": job.info.sample_format,
            "outFrames": out_frames,
            "outSize": job.dst.stat().st_size,
            "gain": gain,
            "seconds": round(time.monotonic() - t0, 3),
        }
        if peak is not None:
            rec["peak"] = peak
            rec["peakUnity"] = peak / gain
        return rec
    finally:
        if tmp.exists():
            tmp.unlink()


def record_is_current(rec: dict | None, job: FileJob, plan: Plan, gain: float) -> bool:
    if not rec or rec.get("settings") != settings_key(job, plan):
        return False
    if rec.get("src") != src_fingerprint(job.src):
        return False
    action = job.action(gain)
    if rec.get("action") != action:
        return False
    if action != "copy" and rec.get("gain") != gain:
        return False
    if not job.dst.is_file() or job.dst.stat().st_size != rec.get("outSize"):
        return False
    try:
        out = read_wav_info(job.dst)
    except KitError:
        return False
    return out.frames == rec.get("outFrames") and out.channels == job.info.channels


def required_gain_db(records: dict[str, dict], jobs: list[FileJob]) -> tuple[float, list[str]]:
    """Kit-wide gain (dB, rounded down to 0.001 dB) keeping every integer output below its ceiling."""
    g = 1.0
    offenders = []
    for job in jobs:
        rec = records.get(job.rel)
        if not job.is_int or not rec or rec.get("peakUnity") is None:
            continue
        ceiling = int_ceiling(job.info.bits)
        if rec["peakUnity"] > ceiling:
            offenders.append(job.rel)
            g = min(g, ceiling / rec["peakUnity"])
    if g >= 1.0:
        return 0.0, offenders
    return math.floor(lin_to_db(g) * 1000.0) / 1000.0, offenders


def load_manifest(out_dir: Path) -> dict:
    p = out_dir / VARIANT_MANIFEST
    if p.is_file():
        try:
            doc = json.loads(p.read_text(encoding="utf-8"))
            if doc.get("kind") == MANIFEST_KIND:
                return doc
        except ValueError:
            pass
    return {}


def write_json_atomic(path: Path, doc: dict) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def base_manifest(plan: Plan, ffver: str) -> dict:
    return {
        "kind": MANIFEST_KIND,
        "schema": 1,
        "derived": True,
        "sampleRate": plan.rate,
        "kitName": plan.kit_name,
        "source": {
            "kitDir": plan.kit_dir.name,
            "sampleRates": plan.source_rates,
            "kitFiles": [kf.name for kf in plan.kit_files],
        },
        "tool": {"name": "tools/kit_resample.py", "version": TOOL_VERSION, "ffmpeg": ffver},
        "resampler": {
            "engine": plan.resampler_engine,
            "aresample": plan.resampler_args,
            "processing": "float64 end to end",
            "phase": "linear, delay-compensated",
        },
        "levelPolicy": {
            "float": ("no gain, no dither; overshoot above 0 dBFS stored losslessly" +
                      (f"; rounded to the {plan.float_grid_bits}-bit grid (--float-grid-bits)"
                       if plan.float_grid_bits else "; full float precision")),
            "int24/int32": "round to nearest, no dither",
            "int16/int8": "TPDF dither",
            "overshoot": "one kit-wide gain (kitGainDb) on every file if any integer output "
                         "would reach full scale",
        },
        "kitGainDb": 0.0,
        "files": {},
    }


def describe_plan(plan: Plan) -> None:
    n_res = sum(j.resample for j in plan.jobs)
    in_bytes = sum(j.info.data_size for j in plan.jobs)
    est_out = sum(j.expected_frames * j.info.block_align for j in plan.jobs)
    print(f"kit:       {plan.kit_name}  ({plan.kit_dir})")
    print(f"kit files: {', '.join(kf.name for kf in plan.kit_files)}")
    print(f"target:    {plan.rate} Hz -> {plan.out_dir}")
    print(f"samples:   {len(plan.jobs)} referenced ({n_res} to resample, "
          f"{len(plan.jobs) - n_res} already at {plan.rate} Hz); source rates {plan.source_rates}")
    print(f"formats:   {', '.join(sorted({j.info.describe() for j in plan.jobs}))}")
    print(f"audio:     {in_bytes / 1e6:.1f} MB in -> ~{est_out / 1e6:.1f} MB out")
    print(f"resampler: {plan.resampler_engine} ({plan.resampler_args})")


def run_convert(args) -> int:
    plan, warnings = make_plan(Path(args.kit), args.rate, Path(args.output) if args.output else None,
                               args.include or [], args.resampler, args.allow_derived_source,
                               probe_resampler=not args.dry_run,
                               float_grid_bits=args.float_grid_bits)
    for w in warnings:
        print(f"WARNING: {w}", file=sys.stderr)
    describe_plan(plan)

    if args.dry_run:
        for kf in plan.kit_files:
            _, desc = set_sample_rate_text(read_text_exact(kf), plan.rate, kf.suffix.lower() == ".json")
            print(f"would write {kf.name}: {desc}")
        for d in plan.docs:
            print(f"would copy  {d.name}")
        for _src, dst in plan.extras:
            print(f"would copy  {dst.relative_to(plan.out_dir)}")
        manifest = load_manifest(plan.out_dir)
        gain = db_to_lin(manifest.get("kitGainDb", 0.0)) if manifest else 1.0
        done = sum(record_is_current(manifest.get("files", {}).get(j.rel), j, plan, gain)
                   for j in plan.jobs) if manifest else 0
        print(f"would process {len(plan.jobs) - done} sample(s); {done} already converted and valid")
        print("dry run: nothing written")
        return 0

    ffver = ffmpeg_version()
    plan.out_dir.mkdir(parents=True, exist_ok=True)
    old = {} if args.force else load_manifest(plan.out_dir)
    manifest = base_manifest(plan, ffver)
    manifest["files"] = old.get("files", {})
    manifest["kitGainDb"] = old.get("kitGainDb", 0.0)
    records: dict[str, dict] = manifest["files"]
    lock = threading.Lock()
    failures: list[str] = []
    t_start = time.monotonic()

    def run_pass(todo: list[FileJob], gain: float, label: str) -> None:
        if not todo:
            return
        print(f"{label}: {len(todo)} file(s), {args.jobs} job(s), kit gain {lin_to_db(gain):+.3f} dB")
        done = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = {ex.submit(convert_one, j, plan, gain): j for j in todo}
            for fut in concurrent.futures.as_completed(futs):
                job = futs[fut]
                done += 1
                try:
                    rec = fut.result()
                except Exception as e:  # noqa: BLE001 — report every failure, keep going
                    with lock:
                        failures.append(f"{job.rel}: {e}")
                        records.pop(job.rel, None)
                    print(f"  [{done}/{len(todo)}] FAILED {job.rel}: {e}", file=sys.stderr)
                    continue
                with lock:
                    records[job.rel] = rec
                    write_json_atomic(plan.out_dir / VARIANT_MANIFEST, manifest)
                if not args.quiet:
                    pk = rec.get("peak")
                    note = f"peak {lin_to_db(pk):+.2f} dBFS" if pk is not None else "verbatim"
                    print(f"  [{done}/{len(todo)}] {rec['action']:8s} {job.rel}  ({note}, {rec['seconds']:.2f}s)")

    gain = db_to_lin(manifest["kitGainDb"])
    todo = [j for j in plan.jobs if not record_is_current(records.get(j.rel), j, plan, gain)]
    if len(todo) < len(plan.jobs):
        print(f"resume: {len(plan.jobs) - len(todo)} sample(s) already converted and valid, skipping")
    run_pass(todo, gain, "convert")

    if not failures:
        need_db, offenders = required_gain_db(records, plan.jobs)
        if offenders and args.overshoot == "fail":
            print(f"ERROR: {len(offenders)} integer sample(s) would reach full scale after resampling "
                  f"(e.g. {offenders[0]}); a kit-wide gain of {need_db:+.3f} dB is needed. "
                  f"Re-run with --overshoot gain to apply it.", file=sys.stderr)
            for rel in offenders:
                records.pop(rel, None)
                kit_path(plan.out_dir, rel).unlink(missing_ok=True)
            write_json_atomic(plan.out_dir / VARIANT_MANIFEST, manifest)
            return 2
        if need_db != manifest["kitGainDb"]:
            if offenders:
                print(f"overshoot: {len(offenders)} integer sample(s) would reach full scale "
                      f"(worst: {max(offenders, key=lambda r: records[r]['peakUnity'])}); applying ONE "
                      f"kit-wide gain of {need_db:+.3f} dB to every file (relative levels unchanged)")
            else:
                print(f"kit gain {manifest['kitGainDb']:+.3f} dB is no longer needed; re-converting at 0 dB")
            manifest["kitGainDb"] = need_db
            gain = db_to_lin(need_db)
            run_pass([j for j in plan.jobs if not record_is_current(records.get(j.rel), j, plan, gain)],
                     gain, "re-convert with kit gain")

    if not failures:
        for kf in plan.kit_files:
            new_text, desc = set_sample_rate_text(read_text_exact(kf), plan.rate,
                                                  kf.suffix.lower() == ".json")
            with open(plan.out_dir / kf.name, "w", encoding="utf-8", newline="") as f:
                f.write(new_text)
            print(f"wrote {kf.name}: {desc}")
        for d in plan.docs:
            shutil.copy2(d, plan.out_dir / d.name)
        for src, dst in plan.extras:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)

    manifest["files"] = {j.rel: records[j.rel] for j in plan.jobs if j.rel in records}
    manifest["conversionWallSeconds"] = round(time.monotonic() - t_start, 1)
    write_json_atomic(plan.out_dir / VARIANT_MANIFEST, manifest)
    print(f"conversion: {manifest['conversionWallSeconds']:.1f}s wall, {len(failures)} failure(s)")
    if failures:
        for f in failures:
            print(f"FAILED: {f}", file=sys.stderr)
        return 1
    return verify_variant(plan.out_dir, args.jobs, plan=plan)


# =============================================================================
# Verification
# =============================================================================

def _scan_int_extremes(path: Path, bits: int) -> tuple[int, int]:
    """Exact (min, max) sample code of an integer WAV, decoded by ffmpeg."""
    fmt, typecode = ("s16le", "h") if bits <= 16 else ("s32le", "i")
    codec = "pcm_s16le" if bits <= 16 else "pcm_s32le"
    proc = subprocess.Popen(["ffmpeg", "-hide_banner", "-nostdin", "-v", "error", "-threads", "1",
                             "-i", str(path), "-f", fmt, "-c:a", codec, "-"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    lo, hi = None, None
    item = array(typecode).itemsize
    buf = b""
    assert proc.stdout is not None
    for chunk in iter(lambda: proc.stdout.read(1 << 22), b""):
        buf += chunk
        usable = len(buf) - len(buf) % item
        a = array(typecode)
        a.frombytes(buf[:usable])
        buf = buf[usable:]
        if a:
            mn, mx = min(a), max(a)
            lo = mn if lo is None else min(lo, mn)
            hi = mx if hi is None else max(hi, mx)
    if proc.wait() != 0 or lo is None:
        raise KitError(f"could not decode {path}")
    return lo, hi


def verify_one(path: Path, rec: dict, target_rate: int) -> tuple[list[str], list[str], dict]:
    errors: list[str] = []
    warns: list[str] = []
    facts: dict = {}
    try:
        out = read_wav_info(path)
    except (KitError, OSError) as e:
        return [str(e)], warns, facts
    if out.rate != target_rate:
        errors.append(f"rate {out.rate} != {target_rate}")
    if out.channels != rec.get("channels"):
        errors.append(f"channels {out.channels} != source {rec.get('channels')}")
    if out.sample_format != rec.get("sampleFormat"):
        errors.append(f"sample format {out.sample_format} != source {rec.get('sampleFormat')}")
    if rec.get("action") == "copy" and out.data_size + out.data_offset > rec.get("src", {}).get("size", 0):
        errors.append("copied file is larger than its source")
    src_rate, src_frames = rec.get("srcRate"), rec.get("srcFrames")
    if src_rate and src_frames is not None:
        exact = src_frames * target_rate / src_rate
        facts["durationErrorSamples"] = out.frames - exact
        if abs(out.frames - exact) > 1.0:
            errors.append(f"length {out.frames} frames vs exact {exact:.2f} (more than one sample period)")
    r = _run(["ffmpeg", "-hide_banner", "-nostdin", "-nostats", "-v", "info", "-threads", "1",
              "-i", str(path), "-af", "aformat=sample_fmts=dblp," + ASTATS,
              "-c:a", "pcm_f64le", "-f", "null", "-"])
    stats = parse_astats(r.stderr)
    if r.returncode != 0 or "Peak level dB" not in stats:
        errors.append("could not decode for the level check")
        return errors, warns, facts
    if stats.get("Number of NaNs", 0) or stats.get("Number of Infs", 0):
        errors.append("contains NaN/Inf samples")
    peak = db_to_lin(stats["Peak level dB"])
    facts["peak"] = peak
    if out.fmt == "pcm":
        lo, hi = _scan_int_extremes(path, out.bits)
        if out.bits <= 16:
            full_hi, full_lo = (1 << 15) - 1, -(1 << 15)
        else:
            step = 1 << (32 - out.bits)  # s24 decodes into the top 24 bits of s32
            full_hi, full_lo = (1 << 31) - step, -(1 << 31)
        if hi >= full_hi or lo <= full_lo:
            msg = f"a sample sits on a full-scale code (min {lo}, max {hi})"
            if rec.get("action") == "copy":
                warns.append(msg + " — present in the source; copied verbatim")
            else:
                errors.append("clipped: " + msg)
    elif peak > 1.0:
        warns.append(f"float peak {lin_to_db(peak):+.3f} dBFS (above 0 dBFS, stored losslessly)")
        facts["floatOver"] = True
    return errors, warns, facts


def verify_variant(out_dir: Path, jobs: int, plan: Plan | None = None) -> int:
    out_dir = out_dir.resolve()
    manifest = load_manifest(out_dir)
    if not manifest:
        print(f"ERROR: {out_dir / VARIANT_MANIFEST} is missing or not a variant manifest", file=sys.stderr)
        return 1
    rate = int(manifest["sampleRate"])
    files: dict[str, dict] = manifest.get("files", {})
    errors: list[str] = []
    warns: list[str] = []

    # 1. Every kit file resolves completely and declares the target rate.
    kit_files = [out_dir / n for n in manifest.get("source", {}).get("kitFiles", [])]
    referenced: set[str] = set()
    for kf in kit_files:
        if not kf.is_file():
            errors.append(f"kit file missing: {kf.name}")
            continue
        sr = read_top_level_sample_rate(kf)
        if sr != rate:
            errors.append(f"{kf.name}: sampleRate is {sr}, expected {rate}")
        for ref in scan_kit_refs(kf)["sampleFile"]:
            rel = str(safe_relpath(ref))
            referenced.add(rel)
            if not kit_path(out_dir, rel).is_file():
                errors.append(f"{kf.name}: sample does not resolve: {rel}")
            elif rel not in files:
                errors.append(f"{rel}: not recorded in the manifest")
    if plan is not None:
        for d in plan.docs:
            if not (out_dir / d.name).is_file():
                errors.append(f"document not copied: {d.name}")

    # 2. Per-file audio checks, in parallel.
    t0 = time.monotonic()
    worst_dur = 0.0
    peaks: list[tuple[float, str]] = []
    over_float = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        futs = {ex.submit(verify_one, kit_path(out_dir, rel), rec, rate): rel
                for rel, rec in files.items() if rel in referenced}
        for fut in concurrent.futures.as_completed(futs):
            rel = futs[fut]
            try:
                e, w, facts = fut.result()
            except Exception as ex_:  # noqa: BLE001
                e, w, facts = [str(ex_)], [], {}
            errors += [f"{rel}: {x}" for x in e]
            warns += [f"{rel}: {x}" for x in w]
            over_float += bool(facts.get("floatOver"))
            worst_dur = max(worst_dur, abs(facts.get("durationErrorSamples", 0.0)))
            if "peak" in facts:
                peaks.append((facts["peak"], rel))

    # 3. Summary (also stored in the manifest).
    actions: dict[str, int] = {}
    for rel, rec in files.items():
        if rel in referenced:
            actions[rec["action"]] = actions.get(rec["action"], 0) + 1
    total_out = sum(rec.get("outSize", 0) for rel, rec in files.items() if rel in referenced)
    peaks.sort(reverse=True)
    summary = {
        "verifiedAt": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "files": len(referenced),
        "actions": actions,
        "outputBytes": total_out,
        "kitGainDb": manifest.get("kitGainDb", 0.0),
        "maxPeakDbfs": round(lin_to_db(peaks[0][0]), 3) if peaks and peaks[0][0] > 0 else None,
        "maxPeakFile": peaks[0][1] if peaks else None,
        "floatFilesOver0dBFS": over_float,
        "worstDurationErrorSamples": round(worst_dur, 3),
        "errors": len(errors),
        "warnings": len(warns),
        "result": "PASS" if not errors else "FAIL",
    }
    manifest["verification"] = summary
    write_json_atomic(out_dir / VARIANT_MANIFEST, manifest)

    print(f"verify: {len(referenced)} file(s) in {time.monotonic() - t0:.1f}s; actions {actions}; "
          f"{total_out / 1e6:.1f} MB; kit gain {summary['kitGainDb']:+.3f} dB; max peak "
          f"{summary['maxPeakDbfs']} dBFS ({summary['maxPeakFile']}); float files over 0 dBFS: "
          f"{over_float}; worst length error {worst_dur:.3f} samples")
    for w in warns[:10]:
        print(f"  warning: {w}")
    if len(warns) > 10:
        print(f"  ... and {len(warns) - 10} more warning(s) (see {VARIANT_MANIFEST})")
    for e in errors:
        print(f"  ERROR: {e}", file=sys.stderr)
    print("verify: PASS" if not errors else f"verify: FAIL ({len(errors)} error(s))")
    return 0 if not errors else 1


# =============================================================================
# Measurement (objective quality evidence)
# =============================================================================

def _sumsq(a: array, start: int = 0, stop: int | None = None) -> float:
    s = a[start:stop]
    if hasattr(math, "sumprod"):
        return math.sumprod(s, s)  # C loop with extended precision (Python 3.12+)
    return math.fsum(x * x for x in s)


def _fft(re_: list[float], im: list[float]) -> None:
    """In-place iterative radix-2 FFT (length must be a power of two)."""
    n = len(re_)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j |= bit
        if i < j:
            re_[i], re_[j] = re_[j], re_[i]
            im[i], im[j] = im[j], im[i]
    size = 2
    while size <= n:
        half = size // 2
        ang = -2.0 * math.pi / size
        wr = [math.cos(ang * k) for k in range(half)]
        wi = [math.sin(ang * k) for k in range(half)]
        for start in range(0, n, size):
            for k in range(half):
                a, b = start + k, start + k + half
                tr = wr[k] * re_[b] - wi[k] * im[b]
                ti = wr[k] * im[b] + wi[k] * re_[b]
                re_[b], im[b] = re_[a] - tr, im[a] - ti
                re_[a] += tr
                im[a] += ti
        size *= 2


def _ffmpeg_f64(inputs: list[str], graph: str, complex_graph: bool = False) -> array:
    cmd = ["ffmpeg", "-hide_banner", "-nostdin", "-v", "error"] + inputs
    cmd += ["-filter_complex", graph, "-map", "[out]"] if complex_graph else ["-af", graph]
    cmd += ["-c:a", "pcm_f64le", "-f", "f64le", "-"]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise KitError("ffmpeg measurement failed: " + r.stderr.decode(errors="replace")[-400:])
    a = array("d")
    a.frombytes(r.stdout)
    return a


def converter_response(src_rate: int, dst_rate: int, args: str) -> dict:
    """Magnitude response of the converter, from its (finite) impulse response."""
    n_in, pos = 16384, 4096
    src = f"aevalsrc=exprs='if(eq(n,{pos}),1,0)':s={src_rate}:d={n_in / src_rate:.9f}"
    ir = _ffmpeg_f64(["-f", "lavfi", "-i", src],
                     f"aformat=sample_fmts=dblp,aresample={dst_rate}:{args},aformat=sample_fmts=dbl")
    n = 1 << max(16, (len(ir) - 1).bit_length())
    re_ = list(ir) + [0.0] * (n - len(ir))
    im = [0.0] * n
    peak_idx = max(range(len(ir)), key=lambda i: abs(ir[i]))
    _fft(re_, im)
    dc = math.hypot(re_[0], im[0]) or 1.0
    mag = [lin_to_db(max(math.hypot(re_[k], im[k]) / dc, 1e-300)) for k in range(n // 2 + 1)]
    hz = dst_rate / n
    pb = range(max(1, int(20.0 / hz)), int(20000.0 / hz) + 1)
    dev = max(abs(mag[k]) for k in pb)
    edges = {}
    for thr in (0.01, 0.1, 3.0):
        k = 1
        while k < n // 2 and mag[k] > -thr:
            k += 1
        edges[thr] = k * hz
    out = {
        "from": src_rate, "to": dst_rate,
        "passbandDeviationDb_20Hz_20kHz": dev,
        "at20kHzDb": mag[int(round(20000.0 / hz))],
        "minus0p01dBHz": edges[0.01], "minus0p1dBHz": edges[0.1], "minus3dBHz": edges[3.0],
        "impulsePeakIndex": peak_idx, "impulseIdealIndex": pos * dst_rate / src_rate,
    }
    if dst_rate > src_rate:
        # Imaging band: everything between the source and destination Nyquist.
        stop = range(int(math.ceil(src_rate / 2.0 / hz)), n // 2 + 1)
        out["imageRejectionDb"] = -max(mag[k] for k in stop)
        out["imageBandHz"] = [src_rate / 2.0, dst_rate / 2.0]
    return out


def alias_rejection(src_rate: int, dst_rate: int, args: str) -> dict:
    """Down-conversion only: energy that a tone above the new Nyquist leaks into the output."""
    res = {}
    for f in (dst_rate / 2.0 * 1.005, (dst_rate + src_rate) / 4.0, src_rate / 2.0 * 0.98):
        src = f"aevalsrc=exprs='0.5*sin(2*PI*{f:.3f}*t)':s={src_rate}:d=1"
        y = _ffmpeg_f64(["-f", "lavfi", "-i", src],
                        f"aformat=sample_fmts=dblp,aresample={dst_rate}:{args},aformat=sample_fmts=dbl")
        mid = y[len(y) // 4: 3 * len(y) // 4]
        rms = math.sqrt(_sumsq(mid) / max(1, len(mid)))
        res[f"{f:.0f}Hz"] = lin_to_db(rms / (0.5 / math.sqrt(2.0)))
    return res


def round_trip(master: Path, variant: Path, gain: float, args: str) -> dict:
    mi = read_wav_info(master)
    ch = mi.channels
    pan = "|".join([f"{ch}C"] + [f"c{i}=c{i}-c{i + ch}" for i in range(ch)])
    # amerge needs explicit layouts; "<n>C" is an unnamed n-channel layout, which
    # keeps the channel order exactly as stored whatever the WAV's mask says.
    fmt = f"aformat=sample_fmts=dblp:channel_layouts={ch}C"

    def graph(tail: str) -> str:
        return (f"[1:a]aformat=sample_fmts=dblp,aresample={mi.rate}:{args},{fmt},"
                f"volume={1.0 / gain:.17g}:precision=double[rt];[0:a]{fmt}[m];"
                f"[m][rt]amerge=inputs=2,pan={pan},{tail}[out]")

    band = f"aformat=sample_fmts=dblp,aresample=40000:{args},aformat=sample_fmts=dbl"
    inputs = ["-i", str(master), "-i", str(variant)]
    res_full = _ffmpeg_f64(inputs, graph("aformat=sample_fmts=dbl"), True)
    res_band = _ffmpeg_f64(inputs, graph(band), True)
    sig_full = _ffmpeg_f64(["-i", str(master)], "aformat=sample_fmts=dbl")
    sig_band = _ffmpeg_f64(["-i", str(master)], band)

    def interior(a: array, rate: int) -> tuple[int, int]:
        e = int(0.010 * rate)  # skip the first/last 10 ms, where the finite file edges dominate
        frames = len(a) // ch
        return e * ch, max(e, frames - e) * ch

    def ratio_db(num: float, den: float) -> float:
        return 10.0 * math.log10(num / den) if num > 0 and den > 0 else float("-inf")

    s0, s1 = interior(sig_band, 40000)
    r0, r1 = interior(res_band, 40000)
    win = int(0.010 * mi.rate) * ch
    floor = min((math.sqrt(_sumsq(sig_full, i, i + win) / win)
                 for i in range(0, len(sig_full) - win, win) if any(sig_full[i:i + win])),
                default=0.0)
    peak_in = max(max(res_band[r0:r1], default=0.0), -min(res_band[r0:r1], default=0.0))
    return {
        "channels": ch,
        "nullInbandInteriorDb": ratio_db(_sumsq(res_band, r0, r1), _sumsq(sig_band, s0, s1)),
        "nullInbandWholeFileDb": ratio_db(_sumsq(res_band), _sumsq(sig_band)),
        "nullFullBandDb": ratio_db(_sumsq(res_full), _sumsq(sig_full)),
        "residualInbandRmsDbfs": 10.0 * math.log10(_sumsq(res_band, r0, r1) / max(1, r1 - r0))
        if _sumsq(res_band, r0, r1) > 0 else float("-inf"),
        "residualInbandPeakDbfs": lin_to_db(peak_in),
        "masterNoiseFloorDbfs": lin_to_db(floor),
    }


def run_measure(args) -> int:
    master_dir, _ = resolve_kit_input(Path(args.master))
    variant_dir = Path(args.variant).resolve()
    manifest = load_manifest(variant_dir)
    if not manifest:
        raise KitError(f"{variant_dir} has no {VARIANT_MANIFEST}")
    eng_args = manifest["resampler"]["aresample"]
    rate = int(manifest["sampleRate"])
    gain = db_to_lin(manifest.get("kitGainDb", 0.0))
    report: dict = {"variant": variant_dir.name, "sampleRate": rate, "resampler": eng_args,
                    "kitGainDb": manifest.get("kitGainDb", 0.0), "converter": [], "files": {}}
    for sr in manifest["source"]["sampleRates"]:
        if sr == rate:
            continue
        resp = converter_response(sr, rate, eng_args)
        if rate < sr:
            resp["aliasRejectionDb"] = alias_rejection(sr, rate, eng_args)
        report["converter"].append(resp)
        extra = (f"image rejection {resp['imageRejectionDb']:.1f} dB over "
                 f"{resp['imageBandHz'][0]:.0f}-{resp['imageBandHz'][1]:.0f} Hz"
                 if "imageRejectionDb" in resp else f"alias leakage {resp.get('aliasRejectionDb')}")
        print(f"converter {sr} -> {rate} Hz: passband deviation (20 Hz-20 kHz) "
              f"{resp['passbandDeviationDb_20Hz_20kHz']:.2e} dB; -0.01 dB at {resp['minus0p01dBHz']:.0f} Hz, "
              f"-0.1 dB at {resp['minus0p1dBHz']:.0f} Hz, -3 dB at {resp['minus3dBHz']:.0f} Hz; {extra}; "
              f"impulse peak at sample {resp['impulsePeakIndex']} (ideal {resp['impulseIdealIndex']:.2f})")
    rels = sorted(rel for rel, rec in manifest["files"].items() if rec.get("action") == "resample")
    if args.files:
        rels = [r for r in args.files.split(",") if r]
    elif len(rels) > args.max_files:
        step = len(rels) / args.max_files
        rels = [rels[int(i * step)] for i in range(args.max_files)]
    for rel in rels:
        res = round_trip(kit_path(master_dir, rel), kit_path(variant_dir, rel), gain, eng_args)
        report["files"][rel] = res
        print(f"{rel}: {res['channels']}ch round-trip null in-band {res['nullInbandInteriorDb']:.1f} dB "
              f"(whole file {res['nullInbandWholeFileDb']:.1f} dB), full band {res['nullFullBandDb']:.1f} dB; "
              f"in-band residual {res['residualInbandRmsDbfs']:.1f} dBFS rms, "
              f"{res['residualInbandPeakDbfs']:.1f} dBFS peak; master noise floor "
              f"{res['masterNoiseFloorDbfs']:.1f} dBFS")
    if report["files"]:
        vals = sorted(r["nullInbandInteriorDb"] for r in report["files"].values())
        whole = [r["nullInbandWholeFileDb"] for r in report["files"].values()]
        floors = [r["masterNoiseFloorDbfs"] for r in report["files"].values()
                  if r["masterNoiseFloorDbfs"] > float("-inf")]
        report["summary"] = {
            "files": len(vals),
            "worstInbandInteriorNullDb": vals[-1],
            "medianInbandInteriorNullDb": vals[len(vals) // 2],
            "worstInbandWholeFileNullDb": max(whole),
            "lowestMasterNoiseFloorDbfs": min(floors) if floors else None,
        }
        resid = max(r["residualInbandRmsDbfs"] for r in report["files"].values())
        report["summary"]["worstInbandResidualRmsDbfs"] = resid
        low = report["summary"]["lowestMasterNoiseFloorDbfs"]
        low_s = f"{low:.1f} dBFS" if low is not None else "n/a"
        print(f"summary over {len(vals)} file(s): in-band round-trip null worst {vals[-1]:.1f} dB, "
              f"median {vals[len(vals) // 2]:.1f} dB (interior); worst in-band residual {resid:.1f} dBFS rms; "
              f"whole-file null worst {max(whole):.1f} dB (file edges); lowest master noise floor {low_s}")
        print("note: a round trip converts twice, so these bound the error of the single "
              "conversion a variant has; 'interior' skips 10 ms at each end, where the filter's "
              "ringing that would lie outside the file is necessarily cut")
    if args.json:
        Path(args.json).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


# =============================================================================
# CLI
# =============================================================================

def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="kit_resample.py",
                                description="Derive a sample-rate variant of a FlamKit kit "
                                            "(offline, once, highest quality).")
    sub = p.add_subparsers(dest="cmd", required=True)

    pc = sub.add_parser("convert", help="write a resampled sibling kit")
    pc.add_argument("kit", help="kit directory (all flamkit*.yaml/json at its root), or one kit file")
    pc.add_argument("--rate", type=int, required=True, help="target sample rate in Hz, e.g. 48000")
    pc.add_argument("-o", "--output", help="output kit directory (default: <kit>-<rate>k beside it)")
    pc.add_argument("-j", "--jobs", type=int, default=min(6, os.cpu_count() or 1),
                    help="files processed in parallel (default: min(6, CPUs))")
    pc.add_argument("--dry-run", action="store_true", help="plan and report only; write nothing")
    pc.add_argument("--overshoot", choices=("gain", "fail"), default="gain",
                    help="integer outputs that would reach full scale: apply one kit-wide gain "
                         "(default) or fail")
    pc.add_argument("--resampler", choices=("auto", "soxr", "swr"), default="auto")
    pc.add_argument("--float-grid-bits", type=int, metavar="N",
                    help="opt-in: round float output to the N-bit integer grid (16-24) so it "
                         "deflates like the master; default keeps full float precision")
    pc.add_argument("--include", action="append", metavar="GLOB",
                    help="extra kit-relative files to copy verbatim (repeatable), e.g. '*.sfz'")
    pc.add_argument("--allow-derived-source", action="store_true",
                    help="permit a derived variant as the source (not recommended)")
    pc.add_argument("--force", action="store_true", help="ignore earlier progress and redo every file")
    pc.add_argument("-q", "--quiet", action="store_true", help="no per-file progress lines")

    pv = sub.add_parser("verify", help="re-run the verification pass on a variant")
    pv.add_argument("variant", help="variant kit directory")
    pv.add_argument("-j", "--jobs", type=int, default=min(6, os.cpu_count() or 1))

    pm = sub.add_parser("measure", help="objective quality report (converter response, round-trip null)")
    pm.add_argument("master", help="native-rate master kit directory")
    pm.add_argument("variant", help="derived variant kit directory")
    pm.add_argument("--max-files", type=int, default=12, help="files to round-trip, spread across the kit")
    pm.add_argument("--files", help="comma-separated kit-relative sample paths instead")
    pm.add_argument("--json", help="also write the report as JSON")

    args = p.parse_args(argv)
    try:
        if args.cmd == "convert":
            if args.jobs < 1:
                raise KitError("--jobs must be >= 1")
            return run_convert(args)
        if args.cmd == "verify":
            return verify_variant(Path(args.variant), max(1, args.jobs))
        return run_measure(args)
    except KitError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("interrupted; re-run the same command to resume", file=sys.stderr)
        return 130


if __name__ == "__main__":
    sys.exit(main())

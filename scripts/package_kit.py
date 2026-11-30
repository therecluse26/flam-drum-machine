#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2024-2026 FLAM Contributors
"""
package_kit.py: build the release archive for ONE kit variant, locally.

This reproduces the staging / zip / split / checksum steps of the earlier
out-of-repo build_release.sh, so publishing no longer depends on an uncommitted
script. It NEVER touches the network: it writes files into --out-dir and prints
the repository-index entry to paste into repo/index.json. Uploading the assets
to a GitHub release stays a deliberate, manual step (see
docs/kit-sample-rate-variants.md).

What goes into the archive (one top-level folder, --folder):
  <folder>/flamkit.yaml          the chosen kit file (--kit-file), renamed
  <folder>/<samples...>          only the samples that kit file references
  <folder>/<coverImage>          if the kit file references one
  <folder>/LICENSE*, README*, ATTRIBUTION*, NOTICE*, ...   root documents
  <folder>/ATTRIBUTION.txt       written from --attribution-text/-file if given
  <folder>/flamkit-variant.json  provenance of a derived variant, trimmed to
                                 the files in this archive
  <folder>/<--include globs>     anything else you name explicitly

The zip is deterministic (sorted entries, fixed timestamps, deflate level 1,
like `zip -1`), so re-running gives byte-identical output and checksums. It
never uses ZIP64 because JUCE's ZipFile cannot read ZIP64; plain 32-bit fields
reach 4 GiB. Archives larger than --split-mib (default 1900 MiB, under GitHub's
2 GiB per-asset limit) are split into <name>.zip.00.part, .01.part, ...;
`cat <name>.zip.*.part > <name>.zip` reassembles them and FlamKit downloads
and joins the parts itself.

Checksums go into <Kit>-SHA256SUMS.txt (merged with an existing file in
--out-dir): one line per uploaded asset, plus one for the whole reassembled
.zip of a split archive. Because that whole .zip is not itself an asset, check
a downloaded split set with `sha256sum -c --ignore-missing`.

USAGE:
  python3 scripts/package_kit.py /path/to/drs-kit-48k --kit-file flamkit-lite.yaml \\
      --depth lite --name DRSKit-2.1-48k-lite --folder DRSKit-48k --out-dir dist/drskit \\
      --base-url https://github.com/<owner>/<repo>/releases/download/kit-drskit-v2.1/
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
import re
import sys
import time
import zipfile
from pathlib import Path, PurePosixPath

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import kit_resample as kr  # noqa: E402  (shared kit-file scanner and WAV parser)

MIB = 1024 * 1024
# JUCE's ZipFile reads the classic 32-bit size/offset fields as unsigned and has
# no ZIP64 support, so the hard ceiling for any archive FlamKit installs is
# 0xFFFFFFFE bytes (0xFFFFFFFF is the ZIP64 escape value).
JUCE_ZIP_LIMIT = 0xFFFFFFFE
SAFE_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]*$")
DEPTH_RX = re.compile(r"^[a-z0-9][a-z0-9-]{0,31}$")


class PackError(Exception):
    pass


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(4 * MIB), b""):
            h.update(chunk)
    return h.hexdigest()


def collect(kit_dir: Path, kit_file: Path, folder: str, includes: list[str],
            attribution: bytes | None) -> tuple[list[tuple[str, Path | bytes]], dict]:
    """Return ([(archive path, source file or literal bytes)], facts)."""
    refs = kr.scan_kit_refs(kit_file)
    entries: dict[str, Path | bytes] = {}

    def add(rel: str, src: Path | bytes) -> None:
        arc = f"{folder}/{rel}"
        if arc in entries:
            return
        if isinstance(src, Path):   # zipfile follows symlinks; only the kit's own files may go in
            kr.require_inside(kit_dir, src, "file")
        entries[arc] = src

    add("flamkit.yaml", kit_file)
    rates: set[int] = set()
    samples: list[str] = []
    for ref in refs["sampleFile"]:
        rel = str(kr.safe_relpath(ref))
        src = kr.kit_path(kit_dir, rel)
        if not src.is_file():
            raise PackError(f"{kit_file.name} references a missing sample: {rel}")
        add(rel, src)
        if rel.lower().endswith((".wav", ".wave")):
            rates.add(kr.read_wav_info(src).rate)
        samples.append(rel)
    for ref in refs["coverImage"]:
        rel = str(kr.safe_relpath(ref))
        src = kr.kit_path(kit_dir, rel)
        if not src.is_file():
            raise PackError(f"{kit_file.name} references a missing coverImage: {rel}")
        add(rel, src)
    if not samples:
        raise PackError(f"{kit_file.name} references no samples")

    for doc in kr.find_doc_files(kit_dir):
        add(doc.name, doc)
    if attribution is not None:
        add("ATTRIBUTION.txt", attribution)
    for pattern in includes:
        hits = [p for p in sorted(kit_dir.glob(pattern)) if p.is_file()]
        if not hits:
            raise PackError(f"--include {pattern!r} matched nothing in {kit_dir}")
        for p in hits:
            rel = p.relative_to(kit_dir).as_posix()
            if any(fnmatch.fnmatch(p.name.lower(), pat) for pat in kr.KIT_FILE_PATTERNS):
                raise PackError(f"--include {rel}: other kit files do not belong in this archive")
            add(rel, p)

    manifest = kr.load_manifest(kit_dir)
    if manifest:
        if not manifest.get("verification", {}).get("result") == "PASS":
            raise PackError(f"{kr.VARIANT_MANIFEST} has no passing verification; run "
                            f"`tools/kit_resample.py verify {kit_dir}` first")
        trimmed = dict(manifest)
        trimmed["files"] = {rel: rec for rel, rec in manifest.get("files", {}).items()
                            if rel in set(samples)}
        trimmed["source"] = dict(manifest.get("source", {}))
        trimmed["packagedKitFile"] = kit_file.name
        trimmed["source"]["kitFiles"] = ["flamkit.yaml"]
        trimmed.pop("verification", None)
        trimmed.pop("conversionWallSeconds", None)
        add(kr.VARIANT_MANIFEST, (json.dumps(trimmed, indent=2) + "\n").encode())

    names_lower = {PurePosixPath(a).name.lower() for a in entries}
    has_licence = any(n.startswith(("license", "licence", "copying")) for n in names_lower)
    facts = {
        "samples": len(samples),
        "sampleRates": sorted(rates),
        "derived": bool(manifest),
        "hasLicence": has_licence,
        "hasAttribution": any(n.startswith("attribution") for n in names_lower),
    }
    return sorted(entries.items()), facts


def write_zip(entries: list[tuple[str, Path | bytes]], out: Path, mtime: float) -> None:
    """Deterministic deflate-1 zip with directory entries and no ZIP64 records."""
    date_time = time.gmtime(max(mtime, 315532800))[:6]  # zip epoch is 1980
    dirs: set[str] = set()
    for arc, _ in entries:
        parts = arc.split("/")[:-1]
        for i in range(1, len(parts) + 1):
            dirs.add("/".join(parts[:i]) + "/")
    items: list[tuple[str, Path | bytes | None]] = [(d, None) for d in dirs]
    items += entries
    items.sort(key=lambda kv: kv[0])

    # zipfile switches to ZIP64 above 2 GiB - 1 to suit readers that use signed
    # 32-bit fields. JUCE reads them unsigned, so raise the threshold to the
    # real 32-bit limit for this write and forbid ZIP64 outright.
    saved = zipfile.ZIP64_LIMIT
    zipfile.ZIP64_LIMIT = JUCE_ZIP_LIMIT
    tmp = out.with_name(out.name + ".partial")
    try:
        with zipfile.ZipFile(tmp, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=1,
                             allowZip64=False) as zf:
            for arc, src in items:
                zi = zipfile.ZipInfo(arc, date_time=date_time)
                zi.create_system = 3
                if src is None:
                    zi.external_attr = (0o40755 << 16) | 0x10
                    zi.compress_type = zipfile.ZIP_STORED
                    zf.writestr(zi, b"")
                    continue
                zi.external_attr = 0o100644 << 16
                zi.compress_type = zipfile.ZIP_DEFLATED
                zi.compress_level = 1      # Python 3.13+ (zf.open() ignores compresslevel=)
                zi._compresslevel = 1      # Python <= 3.12 spelling
                if isinstance(src, bytes):
                    zf.writestr(zi, src, compress_type=zipfile.ZIP_DEFLATED, compresslevel=1)
                    continue
                with open(src, "rb") as fin, zf.open(zi, "w", force_zip64=False) as fout:
                    for chunk in iter(lambda: fin.read(4 * MIB), b""):
                        fout.write(chunk)
    except zipfile.LargeZipFile as e:
        tmp.unlink(missing_ok=True)
        raise PackError(f"archive would need ZIP64, which FlamKit (JUCE ZipFile) cannot read: {e}. "
                        f"Ship a smaller sampling depth or several kits.") from None
    finally:
        zipfile.ZIP64_LIMIT = saved
    if tmp.stat().st_size > JUCE_ZIP_LIMIT:
        tmp.unlink()
        raise PackError("archive exceeds 4 GiB; JUCE ZipFile cannot read it")
    os.replace(tmp, out)


def check_zip(path: Path, expect: int, test_crc: bool) -> None:
    with zipfile.ZipFile(path) as zf:
        infos = zf.infolist()
        for zi in infos:
            # 0x0001 is the ZIP64 extended-information extra field.
            extra, i = zi.extra, 0
            while i + 4 <= len(extra):
                hid, ln = int.from_bytes(extra[i:i + 2], "little"), int.from_bytes(extra[i + 2:i + 4], "little")
                if hid == 0x0001:
                    raise PackError(f"{zi.filename}: ZIP64 record written")
                i += 4 + ln
            if zi.filename.startswith("/") or ".." in zi.filename.split("/"):
                raise PackError(f"unsafe archive path {zi.filename}")
        if len(infos) != expect:
            raise PackError(f"archive has {len(infos)} entries, expected {expect}")
        if test_crc:
            bad = zf.testzip()
            if bad:
                raise PackError(f"CRC check failed for {bad}")
    with open(path, "rb") as f:
        f.seek(max(0, path.stat().st_size - 65557))
        tail = f.read()
    if b"PK\x06\x07" in tail or b"PK\x06\x06" in tail:
        raise PackError("ZIP64 end-of-central-directory record written")


def split(path: Path, part_bytes: int) -> list[Path]:
    parts = []
    with open(path, "rb") as f:
        idx = 0
        while True:
            part = path.with_name(f"{path.name}.{idx:02d}.part")
            written = 0
            with open(part, "wb") as out:
                while written < part_bytes:
                    chunk = f.read(min(4 * MIB, part_bytes - written))
                    if not chunk:
                        break
                    out.write(chunk)
                    written += len(chunk)
            if written == 0:
                part.unlink()
                break
            parts.append(part)
            idx += 1
    return parts


def merge_sums(sums: Path, lines: dict[str, str]) -> None:
    existing: dict[str, str] = {}
    if sums.is_file():
        for line in sums.read_text(encoding="utf-8").splitlines():
            m = re.match(r"^([0-9a-f]{64})\s+\*?(.+)$", line.strip())
            if m:
                existing[m.group(2)] = m.group(1)
    existing.update(lines)
    sums.write_text("".join(f"{h}  {n}\n" for n, h in sorted(existing.items())), encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="package_kit.py",
                                description="Build one kit variant's release archive locally (no network).")
    p.add_argument("kit_dir", help="kit directory (a native master or a variant from tools/kit_resample.py)")
    p.add_argument("--kit-file", default="flamkit.yaml",
                   help="kit file at the root of kit_dir that defines this archive (default flamkit.yaml)")
    p.add_argument("--depth", required=True, help="sampling-depth label for the index, e.g. lite or full")
    p.add_argument("--name", required=True, help="archive base name, e.g. DRSKit-2.1-48k-lite")
    p.add_argument("--folder", required=True, help="top-level folder inside the zip, e.g. DRSKit-48k")
    p.add_argument("--out-dir", required=True, help="where the .zip/.part files and checksums go")
    p.add_argument("--include", action="append", default=[], metavar="GLOB",
                   help="extra kit-relative files to bundle (repeatable), e.g. '*.sfz'")
    g = p.add_mutually_exclusive_group()
    g.add_argument("--attribution-text", help="write this text as ATTRIBUTION.txt")
    g.add_argument("--attribution-file", help="bundle this file as ATTRIBUTION.txt")
    p.add_argument("--split-mib", type=int, default=1900,
                   help="split archives larger than this many MiB into .NN.part files (default 1900)")
    p.add_argument("--sums-name", help="checksum file name (default <first word of --name>-SHA256SUMS.txt)")
    p.add_argument("--base-url", help="release download URL prefix used in the printed index entry")
    p.add_argument("--mtime", type=int,
                   help="timestamp for every entry (default SOURCE_DATE_EPOCH, else newest input)")
    p.add_argument("--no-crc-test", action="store_true", help="skip re-reading the archive to test CRCs")
    p.add_argument("--dry-run", action="store_true", help="list what would be archived; write nothing")
    args = p.parse_args(argv)

    try:
        kit_dir = Path(args.kit_dir).resolve()
        kit_file = kit_dir / args.kit_file
        if not kit_file.is_file() or kit_file.parent != kit_dir:
            raise PackError(f"--kit-file must name a file at the root of {kit_dir}")
        for label, value in (("--name", args.name), ("--folder", args.folder)):
            if not SAFE_NAME.match(value):
                raise PackError(f"{label} {value!r} must be a plain file name ([A-Za-z0-9._-])")
        if not DEPTH_RX.match(args.depth):
            raise PackError("--depth must be lower-case letters, digits or '-' (e.g. lite, full)")
        attribution = None
        if args.attribution_text is not None:
            attribution = (args.attribution_text.rstrip("\n") + "\n").encode()
        elif args.attribution_file:
            attribution = Path(args.attribution_file).read_bytes()

        entries, facts = collect(kit_dir, kit_file, args.folder, args.include, attribution)
        if len(facts["sampleRates"]) != 1:
            raise PackError(f"samples must share one rate; found {facts['sampleRates']}")
        rate = facts["sampleRates"][0]
        if not facts["hasLicence"]:
            print("WARNING: no LICENSE/LICENCE/COPYING file in the archive", file=sys.stderr)
        if not facts["hasAttribution"]:
            print("WARNING: no ATTRIBUTION file; CC-BY kits need one (--attribution-text)", file=sys.stderr)
        raw = sum((len(s) if isinstance(s, bytes) else s.stat().st_size) for _, s in entries)
        print(f"{args.name}: {len(entries)} file(s), {facts['samples']} sample(s) at {rate} Hz, "
              f"{raw / 1e6:.1f} MB uncompressed, depth '{args.depth}'"
              f"{', derived variant' if facts['derived'] else ', native master'}")
        if args.dry_run:
            for arc, src in entries:
                if not arc.rsplit("/", 1)[-1].lower().endswith((".wav", ".wave")):
                    print(f"  {arc}" + ("  (generated)" if isinstance(src, bytes) else ""))
            print("dry run: nothing written")
            return 0

        out_dir = Path(args.out_dir).resolve()
        if out_dir == kit_dir or kit_dir in out_dir.parents:
            raise PackError("--out-dir must be outside the kit directory")
        out_dir.mkdir(parents=True, exist_ok=True)
        zpath = out_dir / f"{args.name}.zip"
        for stale in [zpath, *out_dir.glob(f"{args.name}.zip.*.part")]:
            stale.unlink(missing_ok=True)

        mtime = args.mtime
        if mtime is None:
            env = os.environ.get("SOURCE_DATE_EPOCH")
            mtime = int(env) if env else int(max(s.stat().st_mtime for _, s in entries
                                                 if not isinstance(s, bytes)))
        t0 = time.monotonic()
        write_zip(entries, zpath, mtime)
        n_dirs = len({"/".join(a.split("/")[:i]) for a, _ in entries
                      for i in range(1, len(a.split("/")))})
        check_zip(zpath, len(entries) + n_dirs, not args.no_crc_test)
        size = zpath.stat().st_size
        whole_sha = sha256_file(zpath)
        print(f"wrote {zpath.name}: {size:,} bytes ({size / raw:.1%} of uncompressed) "
              f"in {time.monotonic() - t0:.1f}s, sha256 {whole_sha}")

        sums_lines: dict[str, str] = {}
        variant: dict = {"sampleRate": rate, "depth": args.depth}
        base = args.base_url.rstrip("/") + "/" if args.base_url else "<base-url>/"
        if size > args.split_mib * MIB:
            parts = split(zpath, args.split_mib * MIB)
            joined = hashlib.sha256()
            for part in parts:
                with open(part, "rb") as f:
                    for chunk in iter(lambda: f.read(4 * MIB), b""):
                        joined.update(chunk)
            if joined.hexdigest() != whole_sha:
                raise PackError("split parts do not reassemble to the archive")
            zpath.unlink()
            variant["parts"] = []
            for part in parts:
                h = sha256_file(part)
                sums_lines[part.name] = h
                variant["parts"].append({"url": base + part.name, "sizeBytes": part.stat().st_size,
                                         "checksumSha256": h})
                print(f"  part {part.name}: {part.stat().st_size:,} bytes, sha256 {h}")
            sums_lines[zpath.name] = whole_sha  # the reassembled archive (not an asset)
        else:
            sums_lines[zpath.name] = whole_sha
            variant["downloadUrl"] = base + zpath.name
        variant["sizeBytes"] = size
        variant["checksumSha256"] = whole_sha
        if facts["derived"]:
            variant["derivedFrom"] = kr.load_manifest(kit_dir).get("source", {}).get("sampleRates", [None])[0]

        sums = out_dir / (args.sums_name or f"{args.name.split('-')[0]}-SHA256SUMS.txt")
        merge_sums(sums, sums_lines)
        snippet = out_dir / f"{args.name}.index-variant.json"
        snippet.write_text(json.dumps(variant, indent=2) + "\n", encoding="utf-8")
        print(f"checksums merged into {sums.name}")
        print(f"index variant entry ({snippet.name}):")
        print(json.dumps(variant, indent=2))
        return 0
    except (PackError, kr.KitError, OSError) as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

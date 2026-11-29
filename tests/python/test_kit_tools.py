# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2024-2026 FLAM Contributors
"""
Tests for tools/kit_resample.py and scripts/package_kit.py on small generated
kits (no real kit audio needed). Requires python3 >= 3.10 and ffmpeg.

  python3 -I -m unittest discover -s tests/python -v
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from array import array
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOL = REPO / "tools" / "kit_resample.py"
PACKAGER = REPO / "scripts" / "package_kit.py"
sys.path.insert(0, str(REPO / "tools"))
import kit_resample as kr  # noqa: E402

HAVE_FFMPEG = shutil.which("ffmpeg") is not None


# -----------------------------------------------------------------------------
# Generated audio
# -----------------------------------------------------------------------------

def write_wav(path: Path, chans: list[list[float]], rate: int, fmt: str) -> None:
    """Write a plain (non-extensible) WAV: fmt in int16, int24, float32."""
    n, ch = len(chans[0]), len(chans)
    if fmt == "float32":
        tag, bits = 3, 32
        frames = array("f", [chans[c][i] for i in range(n) for c in range(ch)]).tobytes()
    elif fmt == "int24":
        tag, bits = 1, 24
        out = bytearray()
        for i in range(n):
            for c in range(ch):
                v = max(-8388608, min(8388607, int(round(chans[c][i] * 8388608.0))))
                out += struct.pack("<i", v)[:3]
        frames = bytes(out)
    elif fmt == "int16":
        tag, bits = 1, 16
        frames = array("h", [max(-32768, min(32767, int(round(chans[c][i] * 32768.0))))
                             for i in range(n) for c in range(ch)]).tobytes()
    else:
        raise ValueError(fmt)
    align = ch * bits // 8
    fmt_chunk = struct.pack("<HHIIHH", tag, ch, rate, rate * align, align, bits)
    body = b"WAVE" + b"fmt " + struct.pack("<I", 16) + fmt_chunk + b"data" + struct.pack("<I", len(frames)) + frames
    if len(frames) % 2:
        body += b"\0"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def read_wav(path: Path) -> tuple[kr.WavInfo, list[list[float]]]:
    info = kr.read_wav_info(path)
    with open(path, "rb") as f:
        f.seek(info.data_offset)
        raw = f.read(info.frames * info.block_align)
    ch = info.channels
    if info.fmt == "float":
        a = array("f")
        a.frombytes(raw)
        flat = list(a)
    elif info.bits == 24:
        flat = [int.from_bytes(raw[i:i + 3], "little", signed=True) / 8388608.0 for i in range(0, len(raw), 3)]
    else:
        a = array("h")
        a.frombytes(raw)
        flat = [x / 32768.0 for x in a]
    return info, [flat[c::ch] for c in range(ch)]


def sine(freq: float, rate: int, n: int, amp: float = 0.5) -> list[float]:
    return [amp * math.sin(2 * math.pi * freq * i / rate) for i in range(n)]


def tone_level(x: list[float], freq: float, rate: int) -> float:
    """Amplitude of the `freq` component (single-bin DFT over the interior)."""
    lo, hi = len(x) // 8, len(x) - len(x) // 8
    s = c = 0.0
    for i in range(lo, hi):
        w = 2 * math.pi * freq * i / rate
        s += x[i] * math.sin(w)
        c += x[i] * math.cos(w)
    return 2 * math.hypot(s, c) / (hi - lo)


YAML = """# Test kit — comments and key order must survive
name: "Test Kit"
author: Tester
version: "1.0"
formatVersion: 2   # unknown key, owned by another tool
tags: [a, b]
channels:
  - name: Kick
pieces:
  - name: Kick
    midiNote: 36
    articulations:
      - name: Hit
        layers:
          - { velocityMin: 0.0, velocityMax: 0.5, sampleFile: "Kick/kick_soft.wav" }
          - velocityMin: 0.5
            velocityMax: 1.0
            sampleFile: Kick/kick_hard.wav   # trailing comment
  - name: Snare
    midiNote: 38
    articulations:
      - name: Hit
        layers:
          - sampleFile: 'Snare/snare.wav'
"""


def make_kit(root: Path, fmt: str = "float32", channels: int = 13, rate: int = 44100,
             seconds: float = 0.25, loud: float = 0.5, yaml: str = YAML) -> Path:
    kit = root / "kit"
    n = int(rate * seconds)
    # Distinct tone per channel so a channel swap is detectable.
    for rel, amp in (("Kick/kick_soft.wav", loud * 0.25), ("Kick/kick_hard.wav", loud),
                     ("Snare/snare.wav", loud * 0.5)):
        write_wav(kit / rel, [sine(300.0 + 150.0 * c, rate, n, amp) for c in range(channels)], rate, fmt)
    write_wav(kit / "Unused/unused.wav", [sine(1000, rate, 100)], rate, fmt)
    (kit / "flamkit.yaml").write_text(yaml, encoding="utf-8")
    (kit / "flamkit-lite.yaml").write_text(yaml.replace(
        "          - velocityMin: 0.5\n            velocityMax: 1.0\n"
        "            sampleFile: Kick/kick_hard.wav   # trailing comment\n", ""), encoding="utf-8")
    (kit / "LICENSE.txt").write_text("CC-BY 4.0\n")
    (kit / "README.md").write_text("readme\n")
    (kit / "notes.sfz").write_text("<region>\n")
    return kit


def symlink_or_skip(test: unittest.TestCase, link: Path, target: Path) -> None:
    try:
        link.symlink_to(target)
    except OSError as e:   # e.g. Windows without symlink privilege
        test.skipTest(f"cannot create symlinks here: {e}")


def run(script: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, "-I", str(script), *map(str, args)],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


# -----------------------------------------------------------------------------
# Pure logic (no ffmpeg)
# -----------------------------------------------------------------------------

class KitFileTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="flam-kr-"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_scan_finds_flow_block_and_quoted_paths(self):
        p = self.tmp / "flamkit.yaml"
        p.write_text(YAML + "# sampleFile: commented/out.wav\nnote: 'sampleFile: not/a/key.wav'\n")
        refs = kr.scan_kit_refs(p)
        self.assertEqual(refs["sampleFile"], ["Kick/kick_soft.wav", "Kick/kick_hard.wav", "Snare/snare.wav"])
        self.assertEqual(refs["coverImage"], [])

    def test_scan_json_kit(self):
        p = self.tmp / "flamkit.json"
        p.write_text(json.dumps({"name": "J", "coverImage": "cover.png", "pieces": [
            {"articulations": [{"layers": [{"sampleFile": "a.wav"}, {"sampleFile": "b/c.wav"}]}]}]}))
        refs = kr.scan_kit_refs(p)
        self.assertEqual(refs["sampleFile"], ["a.wav", "b/c.wav"])
        self.assertEqual(refs["coverImage"], ["cover.png"])

    def test_sample_rate_replaced_in_place(self):
        text = "name: x\nsampleRate: 44100   # informational\nbitDepth: 24\n"
        new, desc = kr.set_sample_rate_text(text, 48000, False)
        self.assertEqual(new, "name: x\nsampleRate: 48000   # informational\nbitDepth: 24\n")
        self.assertIn("44100 -> 48000", desc)

    def test_sample_rate_inserted_after_version_only(self):
        new, _ = kr.set_sample_rate_text(YAML, 48000, False)
        lines_old, lines_new = YAML.splitlines(True), new.splitlines(True)
        self.assertEqual(len(lines_new), len(lines_old) + 1)
        idx = lines_new.index("sampleRate: 48000\n")
        self.assertEqual(lines_new[idx - 1], 'version: "1.0"\n')
        del lines_new[idx]
        self.assertEqual(lines_new, lines_old)  # nothing else changed

    def test_sample_rate_crlf_and_nested_keys_untouched(self):
        text = "name: x\r\nversion: 1\r\npieces:\r\n  - sampleRate: 1\r\n"
        new, _ = kr.set_sample_rate_text(text, 48000, False)
        self.assertEqual(new, "name: x\r\nversion: 1\r\nsampleRate: 48000\r\npieces:\r\n  - sampleRate: 1\r\n")

    def test_sample_rate_json(self):
        new, _ = kr.set_sample_rate_text('{\n  "name": "x",\n  "sampleRate": 44100\n}\n', 48000, True)
        self.assertEqual(json.loads(new)["sampleRate"], 48000)
        new, _ = kr.set_sample_rate_text('{\n  "name": "x"\n}\n', 48000, True)
        self.assertEqual(json.loads(new), {"name": "x", "sampleRate": 48000})

    def test_safe_relpath(self):
        self.assertEqual(str(kr.safe_relpath("a/./b/../c.wav")), "a/c.wav")
        self.assertEqual(str(kr.safe_relpath("a\\b.wav")), "a/b.wav")
        for bad in ("../x.wav", "/abs.wav", "C:/x.wav", "a/../../x.wav"):
            with self.assertRaises(kr.KitError):
                kr.safe_relpath(bad)

    def test_wav_header_parser(self):
        p = self.tmp / "x.wav"
        write_wav(p, [sine(440, 44100, 1000)] * 3, 44100, "int24")
        info = kr.read_wav_info(p)
        self.assertEqual((info.fmt, info.bits, info.channels, info.rate, info.frames), ("pcm", 24, 3, 44100, 1000))
        self.assertFalse(info.is_derived)

    def test_kit_gain_is_rounded_down_and_kit_wide(self):
        jobs, records = [], {}
        for i, peak in enumerate((0.5, 1.02, 1.05)):
            info = kr.WavInfo("pcm", 24, 24, 2, 44100, 10, 6, 44, 60, False, 0, "")
            jobs.append(kr.FileJob(f"f{i}", Path("s"), Path("d"), info, True, "pcm_s24le", "x", 11))
            records[f"f{i}"] = {"peakUnity": peak}
        db, offenders = kr.required_gain_db(records, jobs)
        self.assertEqual(offenders, ["f1", "f2"])
        self.assertLessEqual(kr.db_to_lin(db) * 1.05, kr.int_ceiling(24))
        self.assertEqual(db, math.floor(db * 1000) / 1000)


# -----------------------------------------------------------------------------
# End to end through ffmpeg
# -----------------------------------------------------------------------------

@unittest.skipUnless(HAVE_FFMPEG, "ffmpeg not on PATH")
class ConvertTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="flam-kr-"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def convert(self, kit: Path, *extra: str, rate: int = 48000) -> subprocess.CompletedProcess:
        return run(TOOL, "convert", kit, "--rate", str(rate), "--jobs", "3", *extra)

    def test_float_13ch_keeps_channels_order_format_and_layout(self):
        kit = make_kit(self.tmp)
        r = self.convert(kit, "--include", "*.sfz")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        out = self.tmp / "kit-48k"
        self.assertIn("verify: PASS", r.stdout)
        for rel in ("Kick/kick_soft.wav", "Kick/kick_hard.wav", "Snare/snare.wav"):
            src_info, _ = read_wav(kit / rel)
            info, chans = read_wav(out / rel)
            self.assertEqual((info.fmt, info.bits, info.channels, info.rate), ("float", 32, 13, 48000))
            self.assertLessEqual(abs(info.frames - src_info.frames * 48000 / 44100), 1.0)
            self.assertTrue(info.is_derived)
            for c in range(13):
                own = tone_level(chans[c], 300.0 + 150.0 * c, 48000)
                other = tone_level(chans[c], 300.0 + 150.0 * ((c + 1) % 13), 48000)
                self.assertGreater(own, 100 * other, f"{rel} channel {c} moved")
        self.assertFalse((out / "Unused").exists())                     # only referenced samples
        self.assertTrue((out / "LICENSE.txt").is_file())
        self.assertTrue((out / "README.md").is_file())
        self.assertTrue((out / "notes.sfz").is_file())
        new_yaml = (out / "flamkit.yaml").read_text()
        self.assertEqual(new_yaml.replace("sampleRate: 48000\n", "", 1), YAML)
        self.assertEqual(kr.read_top_level_sample_rate(out / "flamkit-lite.yaml"), 48000)
        manifest = json.loads((out / kr.VARIANT_MANIFEST).read_text())
        self.assertTrue(manifest["derived"])
        self.assertEqual(manifest["sampleRate"], 48000)
        self.assertEqual(manifest["kitGainDb"], 0.0)                     # float never needs gain
        self.assertEqual(manifest["verification"]["result"], "PASS")
        self.assertEqual(manifest["resampler"]["engine"], "soxr")
        for rec in manifest["files"].values():
            self.assertNotIn(str(self.tmp), json.dumps(rec))             # no absolute paths

    def test_quality_of_a_tone_is_preserved(self):
        kit = make_kit(self.tmp, channels=1, seconds=0.5)
        self.assertEqual(self.convert(kit).returncode, 0)
        _, src = read_wav(kit / "Kick/kick_hard.wav")
        _, out = read_wav(self.tmp / "kit-48k/Kick/kick_hard.wav")
        a_in, a_out = tone_level(src[0], 300.0, 44100), tone_level(out[0], 300.0, 48000)
        self.assertAlmostEqual(a_out / a_in, 1.0, places=4)

    def test_int24_overshoot_gets_one_kit_wide_gain(self):
        kit = make_kit(self.tmp, fmt="int24", channels=2, loud=1.0)
        # A full-scale square wave overshoots (Gibbs) once band-limited and resampled.
        n = int(44100 * 0.25)
        square = [0.999 if (i // 50) % 2 else -0.999 for i in range(n)]
        write_wav(kit / "Kick/kick_hard.wav", [square, square], 44100, "int24")
        r = self.convert(kit)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("kit-wide gain", r.stdout)
        out = self.tmp / "kit-48k"
        manifest = json.loads((out / kr.VARIANT_MANIFEST).read_text())
        gain_db = manifest["kitGainDb"]
        self.assertLess(gain_db, 0.0)
        gains = {rec["gain"] for rec in manifest["files"].values()}
        self.assertEqual(len(gains), 1)                                   # same gain on every file
        info, chans = read_wav(out / "Kick/kick_hard.wav")
        self.assertEqual((info.fmt, info.bits), ("pcm", 24))
        self.assertLess(max(abs(x) for c in chans for x in c), 1.0 - 1.0 / 8388608)
        # A quiet file is attenuated by exactly the kit gain: relative levels unchanged.
        _, s_in = read_wav(kit / "Snare/snare.wav")
        _, s_out = read_wav(out / "Snare/snare.wav")
        ratio = tone_level(s_out[1], 450.0, 48000) / tone_level(s_in[1], 450.0, 44100)
        self.assertAlmostEqual(20 * math.log10(ratio), gain_db, delta=0.002)

    def test_overshoot_fail_mode_refuses(self):
        kit = make_kit(self.tmp, fmt="int24", channels=1, loud=1.0)
        n = int(44100 * 0.25)
        write_wav(kit / "Kick/kick_hard.wav", [[0.999 if (i // 50) % 2 else -0.999 for i in range(n)]],
                  44100, "int24")
        r = self.convert(kit, "--overshoot", "fail")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("would reach full scale", r.stderr)

    def test_float_overshoot_is_kept_not_clipped(self):
        kit = make_kit(self.tmp, channels=1)
        n = int(44100 * 0.25)
        write_wav(kit / "Kick/kick_hard.wav", [[1.0 if (i // 50) % 2 else -1.0 for i in range(n)]],
                  44100, "float32")
        r = self.convert(kit)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        _, chans = read_wav(self.tmp / "kit-48k/Kick/kick_hard.wav")
        self.assertGreater(max(abs(x) for x in chans[0]), 1.0)
        self.assertIn("above 0 dBFS", r.stdout)

    def test_int16_and_float_grid(self):
        kit = make_kit(self.tmp, fmt="int16", channels=2)
        r = self.convert(kit)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        info, _ = read_wav(self.tmp / "kit-48k/Snare/snare.wav")
        self.assertEqual((info.fmt, info.bits), ("pcm", 16))
        kit2 = make_kit(self.tmp / "g", channels=2)
        r = self.convert(kit2, "--float-grid-bits", "24")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        _, chans = read_wav(self.tmp / "g/kit-48k/Snare/snare.wav")
        self.assertTrue(all((x * 8388608.0).is_integer() for x in chans[0]))

    def test_samples_at_target_rate_are_copied_verbatim(self):
        kit = make_kit(self.tmp, channels=2, rate=48000)
        r = self.convert(kit)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("plain copy", r.stderr)
        for rel in ("Kick/kick_soft.wav", "Snare/snare.wav"):
            self.assertEqual((kit / rel).read_bytes(), (self.tmp / "kit-48k" / rel).read_bytes())
        manifest = json.loads((self.tmp / "kit-48k" / kr.VARIANT_MANIFEST).read_text())
        self.assertEqual({rec["action"] for rec in manifest["files"].values()}, {"copy"})

    def test_resume_skips_valid_outputs_and_redoes_changed_sources(self):
        kit = make_kit(self.tmp, channels=2)
        self.assertEqual(self.convert(kit).returncode, 0)
        out = self.tmp / "kit-48k"
        before = {p: p.stat().st_mtime_ns for p in out.rglob("*.wav")}
        r = self.convert(kit)
        self.assertEqual(r.returncode, 0)
        self.assertIn("resume: 3 sample(s) already converted and valid", r.stdout)
        self.assertEqual(before, {p: p.stat().st_mtime_ns for p in out.rglob("*.wav")})
        # A changed master and a damaged output are both redone.
        write_wav(kit / "Snare/snare.wav", [sine(700, 44100, 5000)] * 2, 44100, "float32")
        with open(out / "Kick/kick_soft.wav", "r+b") as f:
            f.truncate(100)
        r = self.convert(kit)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("resume: 1 sample(s)", r.stdout)
        self.assertEqual(kr.read_wav_info(out / "Snare/snare.wav").frames,
                         kr.expected_frames(5000, 44100, 48000))

    def test_dry_run_writes_nothing(self):
        kit = make_kit(self.tmp, channels=2)
        r = self.convert(kit, "--dry-run")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("sampleRate 48000", r.stdout)
        self.assertFalse((self.tmp / "kit-48k").exists())

    def test_derived_variant_is_refused_as_a_source(self):
        kit = make_kit(self.tmp, channels=2)
        self.assertEqual(self.convert(kit).returncode, 0)
        r = run(TOOL, "convert", self.tmp / "kit-48k", "--rate", "44100", "-o", self.tmp / "back")
        self.assertEqual(r.returncode, 1)
        self.assertIn("derived variant", r.stderr)
        # Even without the manifest, the tag inside the WAVs gives it away.
        (self.tmp / "kit-48k" / kr.VARIANT_MANIFEST).unlink()
        r = run(TOOL, "convert", self.tmp / "kit-48k", "--rate", "44100", "-o", self.tmp / "back")
        self.assertEqual(r.returncode, 1)
        self.assertIn("tag", r.stderr)
        r = run(TOOL, "convert", self.tmp / "kit-48k", "--rate", "44100", "-o", self.tmp / "back",
                "--allow-derived-source")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_refuses_files_that_link_outside_the_kit(self):
        kit = make_kit(self.tmp, channels=1)
        outside = self.tmp / "outside"
        outside.mkdir()
        for rel in ("Snare/snare.wav", "README.md"):
            with self.subTest(rel=rel):
                link = kit / rel
                target = outside / link.name
                link.rename(target)
                symlink_or_skip(self, link, target)
                r = self.convert(kit)
                self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
                self.assertIn("resolves outside the kit directory", r.stderr)
                link.unlink()
                target.rename(link)

    def test_missing_sample_and_bad_output_dir_fail(self):
        kit = make_kit(self.tmp, channels=1)
        (kit / "Snare/snare.wav").unlink()
        r = self.convert(kit)
        self.assertEqual(r.returncode, 1)
        self.assertIn("missing", r.stderr)
        r = run(TOOL, "convert", kit, "--rate", "48000", "-o", kit / "inside")
        self.assertEqual(r.returncode, 1)

    def test_verify_detects_a_damaged_variant(self):
        kit = make_kit(self.tmp, channels=2)
        self.assertEqual(self.convert(kit).returncode, 0)
        out = self.tmp / "kit-48k"
        self.assertEqual(run(TOOL, "verify", out).returncode, 0)
        p = out / "Kick/kick_hard.wav"
        data = p.read_bytes()
        p.write_bytes(data[:-6 * 2 * 4])                                # drop frames, header now lies
        r = run(TOOL, "verify", out)
        self.assertEqual(r.returncode, 1)
        self.assertIn("FAIL", r.stdout)

    def test_measure_reports_deep_null(self):
        kit = make_kit(self.tmp, channels=2, seconds=0.5)
        self.assertEqual(self.convert(kit).returncode, 0)
        report = self.tmp / "m.json"
        r = run(TOOL, "measure", kit, self.tmp / "kit-48k", "--max-files", "2", "--json", report)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        doc = json.loads(report.read_text())
        conv = doc["converter"][0]
        self.assertLess(conv["passbandDeviationDb_20Hz_20kHz"], 1e-3)
        self.assertGreater(conv["imageRejectionDb"], 150)
        for res in doc["files"].values():
            self.assertLess(res["nullInbandInteriorDb"], -120)           # float32 storage floor


@unittest.skipUnless(HAVE_FFMPEG, "ffmpeg not on PATH")
class PackageTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="flam-pk-"))
        kit = make_kit(self.tmp, channels=13, seconds=0.25)
        # Incompressible noise so the archive exceeds 1 MiB and can be split.
        import random
        rnd = random.Random(1)
        write_wav(kit / "Kick/kick_hard.wav", [[rnd.uniform(-0.5, 0.5) for _ in range(44100)]
                                               for _ in range(13)], 44100, "float32")
        r = run(TOOL, "convert", kit, "--rate", "48000", "--jobs", "3")
        assert r.returncode == 0, r.stdout + r.stderr
        self.variant = self.tmp / "kit-48k"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def package(self, *extra: str, kit_file: str = "flamkit-lite.yaml", depth: str = "lite",
                name: str = "TestKit-1.0-48k-lite", out: str = "dist") -> subprocess.CompletedProcess:
        return run(PACKAGER, self.variant, "--kit-file", kit_file, "--depth", depth, "--name", name,
                   "--folder", "TestKit-48k", "--out-dir", self.tmp / out,
                   "--attribution-text", "Test Kit by Tester, CC-BY 4.0.",
                   "--base-url", "https://example.invalid/dl/", *extra)

    def test_lite_archive_layout_and_index_snippet(self):
        r = self.package()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        z = self.tmp / "dist/TestKit-1.0-48k-lite.zip"
        with zipfile.ZipFile(z) as zf:
            names = set(zf.namelist())
            self.assertIn("TestKit-48k/flamkit.yaml", names)
            self.assertNotIn("TestKit-48k/flamkit-lite.yaml", names)
            self.assertIn("TestKit-48k/Kick/kick_soft.wav", names)
            self.assertNotIn("TestKit-48k/Kick/kick_hard.wav", names)    # not in the lite kit file
            self.assertIn("TestKit-48k/ATTRIBUTION.txt", names)
            self.assertIn("TestKit-48k/LICENSE.txt", names)
            self.assertIn("TestKit-48k/Kick/", names)                    # directory entries
            yaml = zf.read("TestKit-48k/flamkit.yaml").decode()
            self.assertEqual(yaml, (self.variant / "flamkit-lite.yaml").read_text())
            manifest = json.loads(zf.read("TestKit-48k/" + kr.VARIANT_MANIFEST))
            self.assertEqual(set(manifest["files"]), {"Kick/kick_soft.wav", "Snare/snare.wav"})
            self.assertEqual(manifest["source"]["kitFiles"], ["flamkit.yaml"])
            self.assertTrue(all(zi.compress_type in (zipfile.ZIP_DEFLATED, zipfile.ZIP_STORED)
                                for zi in zf.infolist()))
        snippet = json.loads((self.tmp / "dist/TestKit-1.0-48k-lite.index-variant.json").read_text())
        self.assertEqual(snippet["sampleRate"], 48000)
        self.assertEqual(snippet["depth"], "lite")
        self.assertEqual(snippet["derivedFrom"], 44100)
        self.assertEqual(snippet["downloadUrl"], "https://example.invalid/dl/TestKit-1.0-48k-lite.zip")
        self.assertEqual(snippet["checksumSha256"], hashlib.sha256(z.read_bytes()).hexdigest())
        self.assertEqual(snippet["sizeBytes"], z.stat().st_size)
        sums = (self.tmp / "dist/TestKit-SHA256SUMS.txt").read_text()
        self.assertIn(f"{snippet['checksumSha256']}  TestKit-1.0-48k-lite.zip", sums)

    def test_archive_is_deterministic(self):
        self.assertEqual(self.package(out="a").returncode, 0)
        self.assertEqual(self.package(out="b").returncode, 0)
        a = (self.tmp / "a/TestKit-1.0-48k-lite.zip").read_bytes()
        b = (self.tmp / "b/TestKit-1.0-48k-lite.zip").read_bytes()
        self.assertEqual(a, b)

    def test_large_archive_is_split_and_reassembles(self):
        r = self.package("--split-mib", "1", kit_file="flamkit.yaml", depth="full",
                         name="TestKit-1.0-48k-full")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        dist = self.tmp / "dist"
        parts = sorted(dist.glob("TestKit-1.0-48k-full.zip.*.part"))
        self.assertGreaterEqual(len(parts), 2)
        self.assertFalse((dist / "TestKit-1.0-48k-full.zip").exists())
        self.assertEqual(parts[0].stat().st_size, 1024 * 1024)
        whole = b"".join(p.read_bytes() for p in parts)
        snippet = json.loads((dist / "TestKit-1.0-48k-full.index-variant.json").read_text())
        self.assertNotIn("downloadUrl", snippet)
        self.assertEqual([p["url"].rsplit("/", 1)[1] for p in snippet["parts"]], [p.name for p in parts])
        self.assertEqual(snippet["checksumSha256"], hashlib.sha256(whole).hexdigest())
        self.assertEqual(snippet["sizeBytes"], len(whole))
        sums = (dist / "TestKit-SHA256SUMS.txt").read_text().splitlines()
        self.assertEqual(len(sums), len(parts) + 1)                      # parts + reassembled zip
        rebuilt = self.tmp / "rebuilt.zip"
        rebuilt.write_bytes(whole)
        with zipfile.ZipFile(rebuilt) as zf:
            self.assertIsNone(zf.testzip())
            self.assertIn("TestKit-48k/Kick/kick_hard.wav", zf.namelist())

    def test_refuses_unverified_variant_and_missing_kit_file(self):
        manifest = json.loads((self.variant / kr.VARIANT_MANIFEST).read_text())
        manifest["verification"]["result"] = "FAIL"
        (self.variant / kr.VARIANT_MANIFEST).write_text(json.dumps(manifest))
        r = self.package()
        self.assertEqual(r.returncode, 1)
        self.assertIn("verification", r.stderr)
        r = self.package(kit_file="nope.yaml")
        self.assertEqual(r.returncode, 1)

    def test_dry_run(self):
        r = self.package("--dry-run")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse((self.tmp / "dist").exists())

    def test_refuses_files_that_link_outside_the_kit(self):
        secret = self.tmp / "secret.txt"
        secret.write_text("not part of the kit\n")
        outside_wav = self.tmp / "outside.wav"
        shutil.copyfile(self.variant / "Kick/kick_soft.wav", outside_wav)
        for rel, target in (("LICENSE.txt", secret), ("Kick/kick_soft.wav", outside_wav)):
            with self.subTest(rel=rel):
                link = self.variant / rel
                saved = link.read_bytes()
                link.unlink()
                symlink_or_skip(self, link, target)
                r = self.package()
                self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
                self.assertIn("resolves outside the kit directory", r.stderr)
                self.assertFalse((self.tmp / "dist/TestKit-1.0-48k-lite.zip").exists())
                link.unlink()
                link.write_bytes(saved)

    def test_links_inside_the_kit_are_followed(self):
        lic = self.variant / "LICENSE.txt"
        (self.variant / "docs").mkdir()
        lic.rename(self.variant / "docs/LICENSE-shared.txt")
        symlink_or_skip(self, lic, Path("docs/LICENSE-shared.txt"))
        r = self.package()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with zipfile.ZipFile(self.tmp / "dist/TestKit-1.0-48k-lite.zip") as zf:
            self.assertEqual(zf.read("TestKit-48k/LICENSE.txt").decode(), "CC-BY 4.0\n")


if __name__ == "__main__":
    unittest.main()

"""Check capture ranges and truthful I/O failures against the production writer."""
from pathlib import Path
import argparse
import os
import struct
import subprocess
import tempfile
import wave
import zlib

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", default=os.environ.get("CC", "cc"))
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix="cdi-capture-") as temp:
    work = Path(temp)
    exe = work / ("capture.exe" if os.name == "nt" else "capture")
    subprocess.run([args.compiler, "-std=c11", "-O2", "-Wall", "-Wextra",
                    "-I", str(root / "runner/include"),
                    "-I", str(root / "external/shared-cores/recomp-presentation-core/include"),
                    str(root / "tests/capture_harness.c"),
                    "-o", str(exe)], check=True)

    def png_pixels(path):
        data = path.read_bytes()
        assert data[:8] == b"\x89PNG\r\n\x1a\n"
        pos, chunks = 8, {}
        while pos < len(data):
            size, = struct.unpack(">I", data[pos:pos + 4])
            kind = data[pos + 4:pos + 8]
            body = data[pos + 8:pos + 8 + size]
            assert struct.unpack(">I", data[pos + 8 + size:pos + 12 + size])[0] == zlib.crc32(kind + body)
            chunks[kind] = chunks.get(kind, b"") + body
            pos += 12 + size
        width, height, depth, color = struct.unpack(">IIBB", chunks[b"IHDR"][:10])
        return width, height, depth, color, zlib.decompress(chunks[b"IDAT"])

    def run(mode, expected=0):
        folder = work / mode
        folder.mkdir()
        result = subprocess.run([str(exe), mode], cwd=folder, capture_output=True)
        assert result.returncode == expected, (mode, result.returncode, result.stderr)
        if expected:
            assert b"cdi capture:" in result.stderr
            assert b"done fields_written=" not in result.stderr
        return folder

    ranged = run("range")
    with wave.open(str(ranged / "audio.wav")) as stream:
        assert (stream.getframerate(), stream.getnchannels(), stream.getsampwidth()) == (37800, 2, 2)
        raw = stream.readframes(stream.getnframes())
    first = int(37800 * 2 / 59.94)
    split = int(37800 * 3 / 59.94) - first
    last = int(37800 * 4 / 59.94) - first
    assert struct.unpack("<" + "h" * (len(raw) // 2), raw) == (3, -3) * split + (4, -4) * (last - split)
    frames = sorted((ranged / "frames").glob("*.png"))
    assert [p.name for p in frames] == ["frame_000003.png", "frame_000004.png"]
    assert all(png_pixels(p) == (1, 1, 8, 2, b"\x00\x12\x34\x56") for p in frames)
    silent = run("silence")
    with wave.open(str(silent / "audio.wav")) as stream:
        assert stream.getnframes() == int(37800 * 4 / 59.94)
        assert set(stream.readframes(stream.getnframes())) == {0}
    image_only = run("image-only")
    assert len(list((image_only / "frames").glob("*.png"))) == 200
    assert not (image_only / "audio.wav").exists()
    for mode in ("short-write", "seek", "flush", "close-wav", "close-frame", "bad-wav", "bad-frame"):
        run(mode, 2)
    if os.name != "nt":
        run("full-device", 2)
    print("Capture PCM range, silence, image-only, frame pixels and output failures passed.")

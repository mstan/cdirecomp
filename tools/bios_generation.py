# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Shared immutable-input BIOS emitter build and incremental generation.

The incremental copy policy originated in HotelMarioRecomp/tools/build.py.
Consumer build policy and title module generation remain with the consumer.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def digest(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def executable(build, name):
    suffix = ".exe" if os.name == "nt" else ""
    for path in (Path(build) / (name + suffix), Path(build) / "Release" / (name + suffix)):
        if path.is_file():
            return path
    raise ValueError(f"Missing built tool: {name}")


def emitter_sources(engine):
    """Fingerprint actual tracked emitter sources, including frontend inputs."""
    result = {}
    for root, paths in ((engine, ["recompiler", "common"]),
                        (engine / "external/m68k-recomp-core", [])):
        names = subprocess.check_output(["git", "-C", str(root), "ls-files", "-z", "--", *paths])
        for name in names.decode("utf-8").split("\0"):
            path = root / name
            if name and path.is_file():
                result[path.relative_to(engine).as_posix()] = digest(path)
    return result


def build_bios_emitter(engine, build, *, cmake="cmake", generator="Ninja", jobs=2,
                       env=None, extra_targets=()):
    engine, build = Path(engine).resolve(strict=True), Path(build).resolve()
    if jobs < 1:
        raise ValueError("jobs must be positive")
    def run(*command):
        subprocess.run([str(arg) for arg in command], env=env, check=True)
    run(cmake, "-S", engine / "recompiler", "-B", build, "-G", generator,
        "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF")
    run(cmake, "--build", build, "--config", "Release", "--target", "CdiRecompBios",
        *extra_targets, "--parallel", jobs)
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    keys = ("CMAKE_C_COMPILER:", "CMAKE_C_FLAGS", "CMAKE_GENERATOR:", "CMAKE_MAKE_PROGRAM:",
            "CMAKE_TOOLCHAIN_FILE:", "CMAKE_BUILD_TYPE:")
    toolchain = {"cmake": str(cmake), "configuration": [line for line in cache.splitlines()
                  if line.startswith(keys)], "sources": emitter_sources(engine)}
    for line in cache.splitlines():
        if line.startswith("CMAKE_C_COMPILER:"):
            compiler = Path(line.split("=", 1)[1])
            toolchain["compiler_sha256"] = digest(compiler)
            version = subprocess.run([str(compiler), "--version"], env=env, text=True,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            toolchain["compiler_version"] = version.stdout
    return executable(build, "CdiRecompBios"), toolchain


def generate_bios(engine, firmware, emitter, output, *, toolchain=None, force=False, env=None,
                  run=None):
    """Return outputs and exact inputs; never open the original source for writing."""
    engine, firmware, emitter = (Path(p).resolve(strict=True) for p in (engine, firmware, emitter))
    output = Path(output).resolve()
    if firmware.is_relative_to(output) or emitter.is_relative_to(output):
        raise ValueError("BIOS generation output must not contain source inputs")
    seeds = engine / "bios/cdrtos_discovered.txt"
    signature = {"format": 1, "firmware_sha256": digest(firmware),
                 "emitter_sha256": digest(emitter), "seeds_sha256": digest(seeds),
                 "toolchain": toolchain or {}}
    stamp = output / "bios-generation.json"
    previous = json.loads(stamp.read_text(encoding="utf-8")) if stamp.is_file() else None
    required = {"bios_identity.h", "cdrtos_full.c", "cdrtos_dispatch.c"}
    outputs = previous.get("outputs", {}) if previous else {}
    complete = required <= outputs.keys() and all((output / name).is_file() and
               digest(output / name) == value for name, value in outputs.items())
    if not force and previous and previous.get("signature") == signature and complete:
        return output, signature
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="cdi-bios-", dir=output.parent) as directory:
        staging = Path(directory)
        command = [str(emitter), str(firmware), "--emit", "--out", str(staging), "--seeds", str(seeds)]
        if run:
            run(command)
        else:
            subprocess.run(command, env=env, check=True)
        generated = {p.name: p for p in staging.iterdir() if p.is_file() and not p.is_symlink()}
        if not required <= generated.keys():
            raise ValueError("BIOS emitter did not produce required outputs")
        if digest(firmware) != signature["firmware_sha256"]:
            raise ValueError("BIOS source changed during generation")
        output.mkdir(parents=True, exist_ok=True)
        for name, source in generated.items():
            destination = output / name
            if not destination.is_file() or destination.read_bytes() != source.read_bytes():
                shutil.copyfile(source, destination)
        # Retire only files this helper previously generated, within this output.
        for name in outputs.keys() - generated.keys():
            destination = output / name
            if destination.parent == output and destination.is_file():
                destination.unlink()
        document = {"signature": signature, "outputs": {name: digest(path) for name, path in generated.items()}}
        stamp.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return output, signature

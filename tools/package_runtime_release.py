#!/usr/bin/env python3
"""Build and audit the runtime-only cdirecomp Windows release archive."""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "external/shared-cores/recomp-platform-core"))
from recomp_archive import payload, sha256, write_entries
from recomp_windows import parse_imports
from recomp_toolchain import compiler_name, executable


ALLOWED_IMPORTS = {
    "kernel32.dll", "msvcrt.dll", "ws2_32.dll", "user32.dll", "gdi32.dll",
    "advapi32.dll", "comdlg32.dll", "shell32.dll", "ole32.dll", "oleaut32.dll",
    "opengl32.dll", "winmm.dll", "imm32.dll", "version.dll", "setupapi.dll",
    "dwmapi.dll", "shlwapi.dll", "combase.dll", "ucrtbase.dll", "ntdll.dll",
    "d2d1.dll", "dwrite.dll", "windowscodecs.dll", "winspool.drv", "dxgi.dll",
}
FORBIDDEN_MARKERS = (b"cedimu", b"clown68000", b"cdioracle", b"cdi_oracle")
FORBIDDEN_BUILD_MARKERS = (
    "cedimu", "clown68000", "clowncommon", "cdi_oracle", "oracle/cdi_oracle", "recompiler/src/",
)
# Text that exists only in the development debug server and its holds.
DEVELOPMENT_MARKERS = (
    b"shared diagnostics transport", b"rings live on", b"frozen at fault",
    b"dispatch_miss_info",
)
# A debug listener needs these; a player build imports none of them.
LISTENER_FUNCTIONS = {"listen", "accept", "accept4", "wsaaccept", "acceptex"}
FORBIDDEN_SUFFIXES = {
    ".rom", ".bin", ".cue", ".iso", ".map", ".obj", ".o", ".pdb",
    ".lib", ".exp", ".ilk", ".log", ".py", ".pyc",
}


def fail(message: str) -> None:
    raise SystemExit(f"ERROR: {message}")


def pe_dump_tool() -> str:
    try:
        tool = str(executable(compiler_name("objdump", "llvm-objdump")))
    except ValueError:
        fail("objdump or llvm-objdump is required to audit PE architecture and imports")
    return tool


def audit_runtime(runtime: Path, dependency_names: set[str]) -> None:
    objdump = pe_dump_tool()
    result = subprocess.run(
        [objdump, "-f", "-p", str(runtime)],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    lowered = result.stdout.lower()
    if "pei-x86-64" not in lowered and not (
            "file format coff-x86-64" in lowered and
            re.search(r"magic\s+020b\s+\(pe32\+\)", lowered)):
        fail(f"{runtime.name} is not a Windows x86-64 PE executable")
    imports = {name.lower() for name in parse_imports(result.stdout)}
    unexpected = sorted(name for name in imports - ALLOWED_IMPORTS - dependency_names
                        if not name.startswith(("api-ms-win-", "ext-ms-win-")))
    missing = sorted({"kernel32.dll", "sdl2.dll"} - imports)
    if unexpected or missing:
        fail(
            "unexpected runtime imports; unexpected="
            f"{unexpected}, missing={missing}, observed={sorted(imports)}"
        )
    binary = runtime.read_bytes().lower()
    leaked = [marker.decode("ascii") for marker in FORBIDDEN_MARKERS
              if marker in binary]
    if leaked:
        fail(f"development/oracle marker found in runtime: {leaked}")


def parse_pe_imports(headers: str) -> set[str]:
    """Lower-case imported function names from `objdump -p` PE output.

    Accepts both table layouts: `vma Hint Member-Name` and
    `vma Ordinal Hint Member-Name` (ordinal `<none>` for by-name imports)."""
    names = set()
    in_table = False
    for line in headers.splitlines():
        if "DLL Name:" in line:
            in_table = True
        elif not line.strip():
            in_table = False
        elif in_table:
            tokens = line.split()
            if len(tokens) >= 3 and re.fullmatch(r"[0-9a-fA-F]+", tokens[0]):
                names.add(tokens[-1].lower())
    return names


def imported_functions(runtime: Path) -> set[str]:
    """Lower-case names of functions the binary imports (PE or ELF)."""
    objdump = pe_dump_tool()
    headers = subprocess.run([objdump, "-p", str(runtime)], check=True,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True).stdout
    if "DLL Name:" in headers:
        return parse_pe_imports(headers)
    names = set()
    dynamic = subprocess.run([objdump, "-T", str(runtime)], check=True,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True).stdout
    for line in dynamic.splitlines():
        if "*UND*" in line:
            names.add(line.split()[-1].split("@")[0].lower())
    return names


def audit_player_profile(runtime: Path, cache_text: str) -> None:
    """Refuse anything but a CDIRECOMP_DEVELOPMENT=OFF player build."""
    if "CDIRECOMP_DEVELOPMENT:BOOL=OFF" not in cache_text:
        fail("player releases must be configured with CDIRECOMP_DEVELOPMENT=OFF; "
             "this build keeps the development rings and TCP debug server")
    from build_provenance import verify
    try:
        record = verify(runtime)
    except (OSError, ValueError) as error:
        fail(f"build record: {error}")
    if record["development"] is not False:
        fail("build record says CDIRECOMP_DEVELOPMENT=ON; refusing to package a development build")
    binary = runtime.read_bytes().lower()
    leaked = [marker.decode("ascii") for marker in DEVELOPMENT_MARKERS if marker in binary]
    if leaked:
        fail(f"development debug-server text found in runtime: {leaked}")
    listener = sorted(imported_functions(runtime) & LISTENER_FUNCTIONS)
    if listener:
        fail(f"runtime imports listener functions: {listener}")


def audit_build_graph(runtime: Path, target: str = "CdiRuntime") -> None:
    build_dir = runtime.resolve().parent
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        fail(f"release CMake cache is missing beside runtime: {cache}")
    cache_text = cache.read_text(encoding="utf-8", errors="replace")
    if "CMAKE_BUILD_TYPE:STRING=Release" not in cache_text:
        fail("runtime was not produced by a CMake Release configuration")
    if "CDI_COSIM_BUILD:BOOL=OFF" not in cache_text:
        fail("runtime release must be built with CDI_COSIM_BUILD=OFF")
    audit_player_profile(runtime, cache_text)

    try:
        ninja = executable("ninja")
    except ValueError:
        fail("ninja is required to audit the native target build graph")
    commands = subprocess.run(
        [ninja, "-C", str(build_dir), "-t", "commands", target],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    ).stdout.lower().replace("\\", "/")
    leaked = [marker for marker in FORBIDDEN_BUILD_MARKERS if marker in commands]
    if leaked:
        fail(f"development/oracle source or library leaked into build graph: {leaked}")


def audit_names(names, prefix):
    for name in names:
        relative = name.removeprefix(prefix)
        lowered = relative.lower()
        if Path(lowered).suffix in FORBIDDEN_SUFFIXES:
            fail(f"forbidden release file: {name}")
        if any(marker.decode("ascii") in lowered
               for marker in FORBIDDEN_MARKERS):
            fail(f"development/oracle name leaked into release: {name}")


def audit_archive(archive: Path, expected: set[str], prefix: str,
                  executable: str = "CdiRuntime.exe") -> None:
    with zipfile.ZipFile(archive) as bundle:
        names = set(bundle.namelist())
        if len(names) != len(bundle.namelist()) or bundle.testzip() is not None:
            fail("release archive contains duplicate entries or failed integrity checks")
        if names != expected:
            fail(
                "release archive differs from its explicit allowlist; "
                f"missing={sorted(expected - names)}, extra={sorted(names - expected)}"
            )
        audit_names(names, prefix)
        runtime_data = bundle.read(prefix + executable).lower()
        if any(marker in runtime_data for marker in FORBIDDEN_MARKERS):
            fail("development/oracle marker leaked into archived runtime")


def runtime_dependencies(runtime: Path, sdl: Path, directories: list[Path]) -> dict[str, Path]:
    """Collect the PE import closure; unknown/missing dependencies fail closed."""
    objdump = pe_dump_tool()
    result = {"SDL2.dll": sdl}
    pending = [runtime, sdl]
    seen = set()
    search = [runtime.resolve().parent, sdl.resolve().parent, *directories]
    while pending:
        path = pending.pop()
        if path.name.lower() in seen:
            continue
        seen.add(path.name.lower())
        output = subprocess.check_output([objdump, "-p", str(path)], text=True)
        for name in re.findall(r"DLL Name:\s*([^\s]+)", output):
            lower = name.lower()
            if lower in ALLOWED_IMPORTS or lower.startswith(("api-ms-win-", "ext-ms-win-")):
                continue
            if lower in {item.lower() for item in result}:
                continue
            candidate = next((directory / name for directory in search if (directory / name).is_file()), None)
            if candidate is None:
                fail(f"missing imported dependency {name}; supply --dll-dir")
            if any(marker.decode() in lower for marker in FORBIDDEN_MARKERS):
                fail(f"development dependency cannot be packaged: {name}")
            result[candidate.name] = candidate
            pending.append(candidate)
    return result


def collect_assets(directory: Path, manifest: Path | None) -> dict[str, Path]:
    if manifest is None:
        fail("--assets requires an explicit --asset-manifest")
    expected = set(manifest.read_text(encoding="utf-8").splitlines())
    result = {}
    for path in directory.rglob("*"):
        if path.is_symlink():
            fail(f"launcher asset symlink is not allowed: {path}")
        if path.is_file():
            relative = path.relative_to(directory)
            if relative.parts[0] not in {"fonts", "img"} or path.suffix.lower() not in {".ttf", ".otf", ".tga", ".png"}:
                fail(f"unexpected launcher asset: {relative}")
            result["assets/" + relative.as_posix()] = path
    if not result:
        fail("launcher asset directory is empty")
    actual = {name.removeprefix("assets/") for name in result}
    if actual != expected:
        fail(f"launcher assets differ from manifest; missing={sorted(expected-actual)}, extra={sorted(actual-expected)}")
    return result


def collect_licenses(directory: Path) -> dict[str, Path]:
    result = {}
    for path in directory.iterdir():
        if path.is_symlink() or not path.is_file() or path.suffix.lower() not in {".txt", ".md"}:
            fail(f"unexpected license file: {path}")
        result["LICENSES/" + path.name] = path
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--product", default="cdirecomp")
    parser.add_argument("--executable", default="CdiRuntime.exe")
    parser.add_argument("--target", default="CdiRuntime")
    parser.add_argument("--assets", type=Path)
    parser.add_argument("--asset-manifest", type=Path)
    parser.add_argument("--licenses", type=Path)
    parser.add_argument("--dll-dir", type=Path, action="append", default=[])
    parser.add_argument("--runtime", type=Path,
                        default=Path("build/runner-release/CdiRuntime.exe"))
    parser.add_argument("--sdl", type=Path,
                        default=Path("build/runner-release/SDL2.dll"))
    parser.add_argument("--config", type=Path,
                        default=Path("player.cfg.example"))
    parser.add_argument("--readme", type=Path,
                        default=Path("RUNTIME-README.md"))
    parser.add_argument("--notices", type=Path,
                        default=Path("THIRD-PARTY-NOTICES.md"))
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    version = args.version.removeprefix("v")
    if not re.fullmatch(r"\d+\.\d+\.\d+", version):
        fail("--version must use MAJOR.MINOR.PATCH")
    executable, product = args.executable, args.product
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", product) or not re.fullmatch(r"[A-Za-z0-9_.-]+\.exe", executable):
        fail("product/executable must be plain file names")
    archive = args.out or Path("dist") / f"{product}-{version}-windows-x64.zip"
    sources = {
        executable: args.runtime,
        "SDL2.dll": args.sdl,
        "player.cfg.example": args.config,
        "README.md": args.readme,
        "THIRD-PARTY-NOTICES.md": args.notices,
    }
    missing = [str(path) for path in sources.values() if not path.is_file()]
    if missing:
        fail("missing allowlisted release input(s): " + ", ".join(missing))
    if args.runtime.name.lower() != executable.lower():
        fail(f"--runtime must be the native {executable} target")
    if args.sdl.name.lower() != "sdl2.dll":
        fail("--sdl must be SDL2.dll")

    sources.update(runtime_dependencies(args.runtime, args.sdl, args.dll_dir))
    if args.assets:
        sources.update(collect_assets(args.assets, args.asset_manifest))
    if args.licenses:
        sources.update(collect_licenses(args.licenses))
    audit_build_graph(args.runtime, args.target)
    audit_runtime(args.runtime, {Path(name).name.lower() for name in sources if name.lower().endswith(".dll")})
    from build_provenance import verify
    identity = verify(args.runtime)
    prefix = f"{product}-{version}/"
    data = payload(sources, version=version, sources={"runtime_sha256": identity["runtime_sha256"]},
                   notices=["THIRD-PARTY-NOTICES.md"])
    if data.hashes[executable] != identity["runtime_sha256"]:
        fail("runtime changed after provenance verification")
    expected = {prefix + name for name in data.hashes}
    audit_names(expected, prefix)
    archive.parent.mkdir(parents=True, exist_ok=True)
    write_entries(archive, data, prefix=prefix, exclusive=False)

    checksum = sha256(archive)
    checksum_path = archive.with_suffix(archive.suffix + ".sha256")
    checksum_path.write_text(f"{checksum}  {archive.name}\n", encoding="ascii")
    print("PASS: Release/OFF native build graph contains no oracle/emulator input")
    print("PASS: player profile (CDIRECOMP_DEVELOPMENT=OFF): no debug listener, rings or holds")
    print(f"PASS: runtime imports are allowlisted: {sorted(ALLOWED_IMPORTS)}")
    print(f"PASS: archive contains exactly {len(expected)} allowlisted files")
    print(f"WROTE: {archive}")
    print(f"SHA256: {checksum}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

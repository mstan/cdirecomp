#!/usr/bin/env python3
"""Package and audit a runtime-only Linux x86_64 CD-i AppImage.

Uses the pinned linuxdeploy/appimagetool workflow used by TombaRecomp. Build
tools, original assets, generated C and provenance sidecars remain outside the
AppDir. Both the staged and extracted payload are audited.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "external/shared-cores/recomp-platform-core"))
from linux.appimage import APPIMAGETOOL, LINUXDEPLOY, deploy_command, fetch, pack_appdir

from build_provenance import verify
from package_runtime_release import (
    FORBIDDEN_MARKERS, FORBIDDEN_SUFFIXES, audit_build_graph, sha256,
)


LEGACY_TOOLS = {
    "linuxdeploy": (
        "https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage",
        "8aea8da0f7f7039d2a2cecb14657d752a222a5e1d3825caeef186c82f751cdd1",
    ),
    "appimagetool": (
        "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage",
        "95cbe7cce9717fce90c484e34052ee7c7f1d7635b33c12525b4776826a7d29b6",
    ),
    "runtime": (
        "https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-x86_64",
        "156f4bdbde9c52d01814600013e0a273f0118dc2de98975f3c8c63427ec79074",
    ),
}


# Versioned releases used by the platform core's native AppImage checks.
TOOLS = {
    "linuxdeploy": LINUXDEPLOY[1:],
    "appimagetool": APPIMAGETOOL[1:],
    "runtime": (
        "https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64",
        "2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d",
    ),
}


def run(*command: str, **kwargs) -> str:
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, **kwargs)
    if result.returncode:
        raise RuntimeError(f"command failed ({result.returncode}): {command}\n{result.stdout}")
    return result.stdout


def audit_elf(path: Path, *, library: bool = False) -> None:
    header = run("readelf", "-h", str(path))
    if "ELF64" not in header or "Advanced Micro Devices X86-64" not in header:
        raise ValueError(f"not a Linux x86_64 ELF: {path}")
    if library and "(SONAME)" not in run("readelf", "-d", str(path)):
        raise ValueError(f"bundled library has no SONAME: {path}")


def audit_appdir(root: Path, product: str, dependency_notices: set[str]) -> dict:
    support = {
        "AppRun", ".DirIcon", f"{product}.desktop", f"{product}.svg",
        f"usr/bin/{product}",
        f"usr/share/applications/{product}.desktop",
        f"usr/share/icons/hicolor/scalable/apps/{product}.svg",
        "usr/share/cdirecomp/README.md",
        "usr/share/cdirecomp/THIRD-PARTY-NOTICES.md",
        "usr/share/cdirecomp/player.cfg.example",
    }
    manifest = {}
    for path in sorted(root.rglob("*")):
        if path.is_dir() and not path.is_symlink():
            continue
        relative = path.relative_to(root).as_posix()
        library = bool(re.fullmatch(r"usr/lib/[^/]+\.so(?:\.\d+)*", relative))
        notice = bool(re.fullmatch(r"usr/share/cdirecomp/licenses/[A-Za-z0-9_.+-]+\.(?:copyright|txt)", relative))
        if relative not in support and relative not in dependency_notices and not library and not notice:
            raise ValueError(f"file outside runtime allowlist: {relative}")
        if path.suffix.lower() in FORBIDDEN_SUFFIXES:
            raise ValueError(f"forbidden release file: {relative}")
        if any(marker.decode() in relative.lower() for marker in FORBIDDEN_MARKERS):
            raise ValueError(f"development/oracle file: {relative}")
        if path.is_symlink():
            resolved = path.resolve(strict=True)
            if not resolved.is_relative_to(root.resolve()):
                raise ValueError(f"symlink leaves AppDir: {relative}")
            manifest[relative] = {"symlink": os.readlink(path)}
        elif path.is_file():
            if library:
                audit_elf(path, library=True)
            manifest[relative] = {"sha256": sha256(path),
                                  "executable": bool(path.stat().st_mode & 0o111)}
        else:
            raise ValueError(f"unsupported staged object: {relative}")
    for required in ("AppRun", f"usr/bin/{product}", "usr/share/cdirecomp/README.md",
                     "usr/share/cdirecomp/THIRD-PARTY-NOTICES.md",
                     "usr/share/cdirecomp/player.cfg.example"):
        if required not in manifest:
            raise ValueError(f"missing runtime resource: {required}")
    runtime = root / "usr/bin" / product
    audit_elf(runtime)
    if any(marker in runtime.read_bytes().lower() for marker in FORBIDDEN_MARKERS):
        raise ValueError("development/oracle marker in runtime")
    linkage = run("ldd", str(runtime))
    if "not found" in linkage:
        raise ValueError(f"unresolved packaged dependency:\n{linkage}")
    return manifest


def collect_library_notices(appdir: Path, runtime: Path) -> dict:
    """Keep the installed Debian/Ubuntu redistribution notices with each ELF."""
    dependencies = dict(re.findall(r"^\s*(\S+) => (/\S+)", run("ldd", str(runtime)), re.M))
    licenses = appdir / "usr/share/cdirecomp/licenses"
    licenses.mkdir()
    owners = {}
    for library in sorted((appdir / "usr/lib").glob("*.so*")):
        if library.is_symlink():
            continue
        soname = re.search(r"\(SONAME\).*\[([^]]+)\]", run("readelf", "-d", str(library)))
        original = Path(dependencies[soname[1]]) if soname and soname[1] in dependencies else None
        if original is None:
            raise ValueError(f"bundled library absent from original dependency closure: {library.name}")
        candidates = [str(original), str(original.resolve())]
        candidates += [path.removeprefix("/usr") for path in candidates if path.startswith("/usr/")]
        owner = None
        for candidate in candidates:
            result = subprocess.run(["dpkg-query", "-S", candidate], text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if result.returncode == 0:
                owner = result.stdout.splitlines()[0].split(": ", 1)[0]
                break
        if owner is None:
            raise ValueError(f"no installed-package provenance for {original}")
        files = run("dpkg-query", "-L", owner).splitlines()
        copyright = next((Path(path) for path in files if path.endswith("/copyright") and Path(path).is_file()), None)
        if copyright is None:
            raise ValueError(f"no redistribution notice for {owner}")
        destination = re.sub(r"[^A-Za-z0-9_.+-]", "-", owner) + ".copyright"
        shutil.copy2(copyright, licenses / destination)
        owners[soname[1]] = {"package": owner, "notice": destination,
                             "system_notice": str(copyright)}
        text = copyright.read_text(errors="replace")
        for name in set(re.findall(r"/usr/share/common-licenses/([A-Za-z0-9.+-]+)", text)):
            name = name.rstrip(".")
            common = Path("/usr/share/common-licenses") / name
            if common.is_file():
                shutil.copy2(common, licenses / f"common-{name}.txt")
    # linuxdeploy also installs distro notices in their standard locations.
    # Admit only the exact notice belonging to a library in this closure.
    allowed = {item["system_notice"].removeprefix("/"): item for item in owners.values()}
    for notice in (appdir / "usr/share/doc").rglob("*"):
        if notice.is_dir():
            continue
        relative = notice.relative_to(appdir).as_posix()
        if relative not in allowed or sha256(notice) != sha256(Path("/") / relative):
            raise ValueError(f"unexpected or altered dependency notice: {relative}")
    return owners


def tool_filename(name):
    return "type2-runtime-x86_64" if name == "runtime" else f"{name}-x86_64.AppImage"


def tool_set(directory):
    # The former continuous URLs no longer serve these bytes. Reuse a
    # complete, verified offline set without mixing generations or replacing it.
    for name, (_, digest) in LEGACY_TOOLS.items():
        path = directory / tool_filename(name)
        if path.is_symlink() or not path.is_file() or sha256(path) != digest:
            return TOOLS, directory / "versioned"
    return LEGACY_TOOLS, directory


def fetch_tools(directory: Path):
    tools, cache = tool_set(directory)
    paths = {name: fetch(cache, (tool_filename(name), *spec)) for name, spec in tools.items()}
    return paths


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--product", default="CdiRuntime")
    parser.add_argument("--version", required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--apprun", type=Path, required=True)
    parser.add_argument("--readme", type=Path, required=True)
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--notices", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--assets", type=Path)
    parser.add_argument("--asset-manifest", type=Path)
    parser.add_argument("--licenses", type=Path)
    parser.add_argument("--tools-dir", type=Path,
                        default=Path.home() / ".cache/recomp-appimage-tools")
    args = parser.parse_args()
    version = args.version.removeprefix("v")
    if not re.fullmatch(r"\d+\.\d+\.\d+", version):
        parser.error("version must use MAJOR.MINOR.PATCH")
    product = args.product
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", product):
        parser.error("product must be a plain file name")
    runtime = args.runtime.resolve(strict=True)
    if runtime.name != product:
        parser.error(f"runtime must be the native {product} target")
    for path in (args.apprun, args.readme, args.config, args.notices):
        if not path.is_file():
            parser.error(f"missing runtime resource: {path}")
    if args.out.exists():
        parser.error(f"output exists; select a fresh path: {args.out}")
    audit_build_graph(runtime, product)
    provenance = verify(runtime)
    audit_elf(runtime)
    directory = Path(tempfile.mkdtemp(prefix=f"appimage-{version}-", dir=runtime.parent))
    appdir = directory / "AppDir"
    (appdir / "usr/bin").mkdir(parents=True)
    payload = appdir / "usr/share/cdirecomp"
    payload.mkdir(parents=True)
    shutil.copy2(runtime, appdir / "usr/bin" / product)
    shutil.copy2(args.apprun, appdir / "AppRun")
    (appdir / "AppRun").chmod(0o755)
    for source, name in ((args.readme, "README.md"), (args.config, "player.cfg.example"),
                         (args.notices, "THIRD-PARTY-NOTICES.md")):
        shutil.copy2(source, payload / name)
    from package_runtime_release import collect_assets, collect_licenses
    resources = {}
    if args.assets:
        resources.update(collect_assets(args.assets, args.asset_manifest))
    if args.licenses:
        resources.update(collect_licenses(args.licenses))
    for name, source in resources.items():
        destination = appdir / "usr/bin" / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
    (appdir / f"{product}.desktop").write_text(
        "[Desktop Entry]\nType=Application\n"
        f"Name={product}\nComment=CD-i LLE development preview\n"
        f"Exec={product}\nIcon={product}\nCategories=Game;\n"
        f"Terminal=false\nStartupNotify=true\nX-AppImage-Version={version}\n", encoding="utf-8")
    # Original vector badge; no game artwork or disc-derived resource.
    (appdir / f"{product}.svg").write_text(
        '<svg xmlns="http://www.w3.org/2000/svg" width="256" height="256" viewBox="0 0 256 256">'
        '<rect width="256" height="256" rx="40" fill="#25354a"/>'
        '<circle cx="128" cy="128" r="88" fill="#e2e7ed"/>'
        '<circle cx="128" cy="128" r="22" fill="#25354a"/>'
        '<path d="M54 174h148v28H54z" fill="#e64b45"/></svg>', encoding="utf-8")
    (appdir / ".DirIcon").symlink_to(f"{product}.svg")
    tools = fetch_tools(args.tools_dir)
    deploy, appimagetool, appimage_runtime = tools["linuxdeploy"], tools["appimagetool"], tools["runtime"]
    env = os.environ | {"NO_STRIP": "1", "ARCH": "x86_64"}
    command = deploy_command(deploy, appdir, [appdir / "usr/bin" / product],
                             desktop=appdir / f"{product}.desktop", icon=appdir / f"{product}.svg")
    (directory / "linuxdeploy.log").write_text(run(*map(str, command), env=env))
    # appimagetool rewrites its root desktop file as a regular file. Normalize
    # linuxdeploy's link before the audit so the final manifest stays exact.
    desktop = appdir / f"{product}.desktop"
    if desktop.is_symlink():
        target = desktop.resolve(strict=True)
        if not target.is_relative_to(appdir.resolve()):
            raise ValueError("desktop symlink leaves AppDir")
        contents = target.read_bytes()
        desktop.unlink()
        desktop.write_bytes(contents)
    library_notices = collect_library_notices(appdir, runtime)
    dependency_notices = {item["system_notice"].removeprefix("/")
                          for item in library_notices.values()}
    dependency_notices.update("usr/bin/" + name for name in resources)
    staged = audit_appdir(appdir, product, dependency_notices)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    output = args.out.resolve()
    pack_appdir(appimagetool, appimage_runtime, appdir, output, env=env,
                log=directory / "appimagetool.log")
    extracted = directory / "verify-extracted"
    extracted.mkdir()
    run(str(output), "--appimage-extract", cwd=extracted)
    packaged = audit_appdir(extracted / "squashfs-root", product, dependency_notices)
    if staged != packaged:
        changed = {path: {"staged": staged.get(path), "packaged": packaged.get(path)}
                   for path in staged.keys() | packaged.keys() if staged.get(path) != packaged.get(path)}
        raise ValueError(f"AppImage payload differs from audited AppDir: {changed}")
    versions = run("readelf", "--version-info", str(appdir / "usr/bin" / product))
    required_glibc = sorted(set(re.findall(r"GLIBC_([\d.]+)", versions)),
                            key=lambda version: tuple(map(int, version.split("."))))
    checksum = sha256(output)
    Path(str(output) + ".sha256").write_text(f"{checksum}  {output.name}\n", encoding="ascii")
    Path(str(output) + ".audit.json").write_text(json.dumps({
        "scope": "runtime packaging only; no full campaign claim",
        "version": version, "sha256": checksum,
        "linked_runtime_sha256": provenance["runtime_sha256"],
        "packaged_runtime_sha256": sha256(appdir / "usr/bin" / product),
        "runtime_glibc_versions": required_glibc, "files": packaged,
        "bundled_library_notices": library_notices,
        "packager_sha256": sha256(Path(__file__)),
        "tool_sha256": {name: sha256(path) for name, path in tools.items()},
    }, indent=2) + "\n", encoding="utf-8")
    print(f"PASS: linked provenance, Release/COSIM OFF graph, ELF/dependency and payload audits ({len(packaged)} files)")
    print(f"WROTE: {output}\nSHA256: {checksum}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

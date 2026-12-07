"""Packages must reject stale or missing launcher assets."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"tools"))
from package_runtime_release import collect_assets, audit_archive, audit_player_profile, parse_pe_imports
import hashlib
import json
import zipfile
import os
import warnings

class LauncherAssets(unittest.TestCase):
    def test_exact_manifest_and_stale_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)
            assets=root/"assets"
            (assets/"img").mkdir(parents=True)
            image=assets/"img/title.png"
            image.write_bytes(b"fixture")
            manifest=root/"manifest.txt"
            manifest.write_text("img/title.png\n")
            self.assertEqual(set(collect_assets(assets,manifest)),{"assets/img/title.png"})
            stale=assets/"img/other-console.tga"
            stale.write_bytes(b"stale fixture")
            with self.assertRaises(SystemExit):collect_assets(assets,manifest)
            stale.unlink()
            image.unlink()
            with self.assertRaises(SystemExit):collect_assets(assets,manifest)

    def test_manifest_is_required(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaises(SystemExit):collect_assets(Path(directory),None)

    def test_asset_symlink_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);assets=root/"assets";(assets/"img").mkdir(parents=True)
            source=root/"original.png";source.write_bytes(b"fixture")
            try:os.symlink(source,assets/"img/title.png")
            except OSError:self.skipTest("host cannot create symlinks")
            manifest=root/"manifest.txt";manifest.write_text("img/title.png\n")
            with self.assertRaises(SystemExit):collect_assets(assets,manifest)

    def test_archive_exact_names_and_forbidden_payload(self):
        with tempfile.TemporaryDirectory() as directory:
            archive=Path(directory)/"fixture.zip"
            with zipfile.ZipFile(archive,"x") as bundle:
                bundle.writestr("CdiMenu.exe",b"native runtime fixture")
                bundle.writestr("build.json",'{"product":"CDiMenuRecomp"}')
            expected={"CdiMenu.exe","build.json"}
            audit_archive(archive,expected,"","CdiMenu.exe")
            with self.assertRaises(FileExistsError):zipfile.ZipFile(archive,"x")
            with self.assertRaises(SystemExit):audit_archive(archive,{"CdiMenu.exe"},"","CdiMenu.exe")
            with zipfile.ZipFile(archive,"a") as bundle:bundle.writestr("firmware.rom",b"retail fixture")
            with self.assertRaises(SystemExit):audit_archive(archive,expected|{"firmware.rom"},"","CdiMenu.exe")
            duplicate=Path(directory)/"duplicate.zip"
            with warnings.catch_warnings():
                warnings.simplefilter("ignore",UserWarning)
                with zipfile.ZipFile(duplicate,"x") as bundle:
                    bundle.writestr("CdiMenu.exe",b"fixture")
                    bundle.writestr("CdiMenu.exe",b"fixture")
            with self.assertRaises(SystemExit):audit_archive(duplicate,{"CdiMenu.exe"},"","CdiMenu.exe")

class PlayerProfile(unittest.TestCase):
    """Release packagers refuse development (rings + TCP debug server) builds."""
    def runtime(self,root,development,payload=b"player fixture"):
        runtime=root/"CdiRuntime.exe";runtime.write_bytes(payload)
        source=root/"input.c";source.write_text("int fixture;\n")
        digest=lambda path:hashlib.sha256(path.read_bytes()).hexdigest()
        (root/"CdiRuntime.exe.build.json").write_text(json.dumps({"schema":2,
            "runtime_sha256":digest(runtime),"development":development,
            "inputs":[{"path":str(source),"sha256":digest(source)}]}))
        return runtime

    def test_development_record_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            runtime=self.runtime(Path(directory),True)
            with self.assertRaises(SystemExit):
                audit_player_profile(runtime,"CDIRECOMP_DEVELOPMENT:BOOL=OFF\n")

    def test_development_configuration_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            runtime=self.runtime(Path(directory),False)
            with self.assertRaises(SystemExit):
                audit_player_profile(runtime,"CDIRECOMP_DEVELOPMENT:BOOL=ON\n")

    def test_record_without_profile_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);runtime=self.runtime(root,False)
            sidecar=root/"CdiRuntime.exe.build.json"
            record=json.loads(sidecar.read_text());del record["development"];record["schema"]=1
            sidecar.write_text(json.dumps(record))
            with self.assertRaises(SystemExit):
                audit_player_profile(runtime,"CDIRECOMP_DEVELOPMENT:BOOL=OFF\n")

    def test_pe_import_tables_are_parsed(self):
        headers=("\tDLL Name: WS2_32.dll\n\tvma:     Ordinal  Hint  Member-Name  Bound-To\n"
                 "\t0335c000  <none>  0059  WSAStartup\n\t0335c008  <none>  00a3  bind\n\n"
                 "\tDLL Name: ws2_32.dll\n\tvma:  Hint/Ord Member-Name Bound-To\n"
                 "\t2c5d4\t   33  listen\n\n")
        self.assertEqual(parse_pe_imports(headers),{"wsastartup","bind","listen"})

    def test_debug_server_text_is_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            runtime=self.runtime(Path(directory),False,b"[fault-hold] frozen at fault; rings live on :%d")
            with self.assertRaises(SystemExit):
                audit_player_profile(runtime,"CDIRECOMP_DEVELOPMENT:BOOL=OFF\n")

if __name__=="__main__":unittest.main()

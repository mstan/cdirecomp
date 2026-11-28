"""Packages must reject stale or missing launcher assets."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"tools"))
from package_runtime_release import collect_assets, audit_archive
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

if __name__=="__main__":unittest.main()

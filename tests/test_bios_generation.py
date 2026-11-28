"""Invalidation and immutable-input contract for the shared BIOS driver."""
from pathlib import Path
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from bios_generation import generate_bios

class Generation(unittest.TestCase):
    def test_exact_inputs_and_unchanged_outputs(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);(root/"bios").mkdir()
            firmware=root/"firmware.rom";firmware.write_bytes(b"original")
            emitter=root/"emitter.exe";emitter.write_bytes(b"compiler")
            seeds=root/"bios/cdrtos_discovered.txt";seeds.write_text("seeds")
            out=root/"generated";calls=[]
            def run(command):
                calls.append(command);staging=Path(command[command.index("--out")+1])
                for name in ("bios_identity.h","cdrtos_full.c","cdrtos_dispatch.c"):
                    (staging/name).write_text("unchanged output")
            def generate(**kwargs):
                return generate_bios(root,firmware,emitter,out,run=run,**kwargs)
            generate();mtime=(out/"cdrtos_full.c").stat().st_mtime_ns
            generate();self.assertEqual(len(calls),1)
            for path in (firmware,emitter,seeds):
                path.write_bytes(path.read_bytes()+b"changed");generate()
            self.assertEqual(len(calls),4)
            generate(toolchain={"compiler":"different toolchain"});self.assertEqual(len(calls),5)
            self.assertEqual((out/"cdrtos_full.c").stat().st_mtime_ns,mtime)
            self.assertEqual(firmware.read_bytes(),b"originalchanged")
            (out/"cdrtos_full.c").write_text("corrupt")
            generate(toolchain={"compiler":"different toolchain"});self.assertEqual(len(calls),6)
            self.assertEqual((out/"cdrtos_full.c").read_text(),"unchanged output")

if __name__=="__main__":unittest.main()

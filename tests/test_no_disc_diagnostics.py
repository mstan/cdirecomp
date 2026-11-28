from pathlib import Path
import subprocess,sys,tempfile
with tempfile.TemporaryDirectory(prefix="cdi-no-disc-") as directory:
    root=Path(directory);profile=root/"player.cfg";profile.write_text("fixture profile")
    result=subprocess.run([sys.argv[1],str(profile.as_posix())],check=True,capture_output=True,text=True)
    if result.stderr:raise RuntimeError(result.stderr)
    data=(root/"diagnostics-input.log").read_text()
    if "CDI INPUT 1" not in data or "I 1 3 0 0" not in data or "P " not in data:raise RuntimeError(data)
    print("PASS: no-disc recording header, bound plan and input frame")

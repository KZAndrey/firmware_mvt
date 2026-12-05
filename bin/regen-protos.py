"""Regenerate nanopb headers, including MOVETAIN's persisted Impulse setting."""
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
tools = root / "nanopb-0.4.9" / "generator-bin"
protoc = tools / ("protoc.exe" if os.name == "nt" else "protoc")
output = root / "src" / "mesh" / "generated"

# Protobufs is an upstream submodule. Build in a copy so its checkout stays clean.
with tempfile.TemporaryDirectory() as temp:
    staged = Path(temp) / "protobufs"
    shutil.copytree(root / "protobufs", staged, ignore=shutil.ignore_patterns(".git"))
    schema = staged / "meshtastic" / "config.proto"
    text = schema.read_text(encoding="utf8")
    anchor = "    BuzzerMode buzzer_mode = 13;"
    if text.count(anchor) != 1:
        raise ValueError("Review MOVETAIN DeviceConfig field 60 against the updated upstream schema")
    schema.write_text(text.replace(anchor, anchor + """
    // MOVETAIN: zero disables Impulse, otherwise pin * 2 + activeHigh.
    uint32 impulse_output = 60;
    uint32 impulse_output_2 = 61;"""), encoding="utf8")
    files = sorted(path.relative_to(staged).as_posix() for path in (staged / "meshtastic").glob("*.proto"))
    subprocess.run([str(protoc), "--experimental_allow_proto3_optional",
                    f"--nanopb_out=-S.cpp -v:{output}", "-I.", *files],
                   cwd=staged, check=True, env={**os.environ,"PATH":str(tools)+os.pathsep+os.environ["PATH"]})

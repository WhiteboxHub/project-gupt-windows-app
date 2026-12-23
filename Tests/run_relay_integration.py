"""Run the native relay adapter test against a disposable local Common server."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import urllib.request

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument("--common", type=Path, default=root.parent / "project-gupt-common")
parser.add_argument("--exe", type=Path, default=root / "build_msvc/Release/GuptRelayTests.exe")
args = parser.parse_args()
server = args.common.resolve() / "services/signaling/server.js"
script = (
    "const {server}=require(process.argv[1]);"
    "server.listen(0,'127.0.0.1',()=>console.log(server.address().port));"
)
process = subprocess.Popen(
    ["node", "-e", script, str(server)], stdout=subprocess.PIPE, text=True
)
try:
    port = int(process.stdout.readline().strip())
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/register", timeout=5) as response:
        registration = json.load(response)
    env = dict(os.environ, GUPT_TEST_HOST_SECRET=registration["hostSecret"])
    result = subprocess.run(
        [str(args.exe.resolve()), str(port), registration["sessionId"]],
        env=env, timeout=35, check=False
    )
finally:
    process.terminate()
    process.wait(timeout=5)

raise SystemExit(result.returncode)

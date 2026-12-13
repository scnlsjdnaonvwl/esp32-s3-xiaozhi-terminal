"""Check that the embedded chat page JavaScript parses in Node.js."""

from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory


html = (Path(__file__).resolve().parents[1] / "main" / "chat.html").read_text(encoding="utf-8")
scripts = re.findall(r"<script\b[^>]*>(.*?)</script>", html, flags=re.IGNORECASE | re.DOTALL)
assert scripts, "No inline JavaScript found"

with TemporaryDirectory() as directory:
    for number, source in enumerate(scripts, start=1):
        path = Path(directory) / f"chat_{number}.js"
        path.write_text(source, encoding="utf-8")
        subprocess.run(["node", "--check", str(path)], check=True)

print(f"chat.html: {len(scripts)} embedded script(s) parsed")

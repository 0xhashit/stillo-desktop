"""Install notices for each privately shipped library, including the DRM driver libraries."""
from pathlib import Path
import hashlib
import shutil
import sys
import tarfile

out = Path(sys.argv[1])
out.mkdir()
for row in Path("vm/guest/wlroots").read_text().splitlines():
    if not row.startswith('"') or "|https://" not in row:
        continue
    name, url, sha, _ = row[1:].split("|")
    source = Path("/var/cache/fagran-lab/wlroots-src") / url.split("/")[-1]
    if hashlib.sha256(source.read_bytes()).hexdigest() != sha:
        sys.exit(f"Changed archive for {name}")
    if name.startswith("libdrm-"):
        # The libdrm release keeps the notices in individual sources.
        shutil.copyfile("/usr/share/doc/libdrm2/copyright", out / name)
        continue
    with tarfile.open(source) as archive:
        license = next(m for m in archive if m.isfile() and m.name.split("/")[1:] in (["COPYING"], ["LICENSE"]))
        (out / name).write_bytes(archive.extractfile(license).read())

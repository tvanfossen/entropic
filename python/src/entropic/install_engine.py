# SPDX-License-Identifier: Apache-2.0
"""``entropic install-engine`` — fetch the matching native tarball.

Behaviour:
    1. Detect backend (``cuda`` if ``nvidia-smi`` reports a GPU, else ``cpu``).
    2. Resolve install root: ``$ENTROPIC_HOME`` if set, else ``~/.entropic``.
    3. Download
       ``https://github.com/tvanfossen/entropic/releases/download/v{ver}/
       entropic-{ver}-linux-x86_64-{backend}.tar.gz`` plus ``.sha256`` sidecar.
    4. Verify checksum.
    5. Extract under the install root (tarballs lay out
       ``{root}/entropic/{bin,lib,include,share}``).

Idempotent: the download and extraction are skipped only when the stamp
records this version, backend and published checksum AND the version's
library is on disk (gh#219, v2.14.8). A sha-only stamp, or the right stamp
over another version's files, reinstalls and says why. One install at a time
holds a lock on the root.
"""

from __future__ import annotations

import fcntl
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

from entropic import __version__

#: gh#219: the stamp records what was installed, not just a hash.
STAMP_NAME = ".entropic-engine.json"
#: Serialises installs into one root (rmtree, extract and stamp interleaved).
LOCK_NAME = ".entropic-install.lock"

RELEASE_URL_TEMPLATE = (
    "https://github.com/tvanfossen/entropic/releases/download/"
    "v{version}/entropic-{version}-linux-x86_64-{backend}.tar.gz"
)


## @brief Return "cuda" if nvidia-smi succeeds, else "cpu".
## @return "cuda" when nvidia-smi runs successfully, otherwise "cpu".
## @req REQ-PROD-003
## @version 2.1.0
def _detect_backend() -> str:
    """Return ``"cuda"`` if nvidia-smi succeeds, else ``"cpu"``."""
    try:
        result = subprocess.run(
            ["nvidia-smi", "--query-gpu=name", "--format=csv,noheader"],
            capture_output=True,
            timeout=5,
            check=False,
        )
    except (FileNotFoundError, subprocess.TimeoutExpired):
        return "cpu"
    return "cuda" if result.returncode == 0 and result.stdout.strip() else "cpu"


## @brief Return the resolved install root ($ENTROPIC_HOME or ~/.entropic).
## @utility
## @version 2.1.0
def _install_root() -> Path:
    """Return the resolved install root (``$ENTROPIC_HOME`` or ``~/.entropic``)."""
    home = os.environ.get("ENTROPIC_HOME")
    return Path(home) if home else Path.home() / ".entropic"


## @brief Return the lowercase hex SHA256 of path.
## @return Lowercase hex SHA256 digest of the file's bytes.
## @req REQ-PROD-003
## @version 2.1.0
def _sha256_of(path: Path) -> str:
    """Return the lowercase hex SHA256 of ``path``."""
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


## @brief Stream url to dest; raise URLError or HTTPError on failure.
## @utility
## @version 2.1.0
def _download(url: str, dest: Path) -> None:
    """Stream ``url`` to ``dest``; raise URLError or HTTPError on failure."""
    print(f"  downloading {url}", file=sys.stderr)
    with urllib.request.urlopen(url) as response, dest.open("wb") as out:
        shutil.copyfileobj(response, out)


## @brief Fetch the .sha256 sidecar and return the bare hash.
## @return The bare hash: the first token of the published .sha256 companion.
## @req REQ-PROD-003
## @version 2.1.0
def _expected_sha256(version: str, backend: str, scratch: Path) -> str:
    """Fetch the .sha256 sidecar and return the bare hash."""
    sha_url = RELEASE_URL_TEMPLATE.format(version=version, backend=backend) + ".sha256"
    sha_file = scratch / "tarball.sha256"
    _download(sha_url, sha_file)
    # `sha256sum` output format: "<hash>  <filename>". Take the first token.
    return sha_file.read_text().split()[0].strip()


## @brief Whether the install under root is this version, backend and hash.
## gh#219 (v2.14.8): a sha-only stamp trusted a sidecar that says nothing
## about the files. A consumer got "already installed" for 2.13.2 with only
## librentropic.so.2.14.5 on disk. Now the stamp must name the version,
## backend and hash, and the version's library must exist.
## @return (True, "") when current; otherwise (False, why) for the log.
## @req REQ-PROD-003
## @version 2.14.8
def _verify_existing(
    root: Path, expected_hash: str, version: str, backend: str
) -> tuple[bool, str]:
    """True only when the stamp and the files on disk both match."""
    stamp = root / STAMP_NAME
    lib = root / "entropic" / "lib" / f"librentropic.so.{version}"
    want = {"version": version, "backend": backend, "sha256": expected_hash}
    try:
        recorded = json.loads(stamp.read_text())
    except (OSError, ValueError):
        recorded = None
    if recorded != want:
        return False, f"no stamp for {version}/{backend} with the published sha256"
    if not lib.is_file():
        return False, f"stamp matches but {lib} is missing"
    return True, ""


## @brief Wipe root/entropic then extract tarball into root.
## @utility
## @version 2.1.0
def _extract_to(tarball: Path, root: Path) -> None:
    """Wipe ``root/entropic`` then extract tarball into ``root``."""
    target = root / "entropic"
    if target.exists():
        shutil.rmtree(target)
    root.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tarball, "r:gz") as tf:
        tf.extractall(root, filter="data")


## @brief Install the engine tarball; return process-style exit code.
## v2.14.8 (gh#219): holds a lock on the root for the whole install, skips
## only a verified install, and stamps version, backend and hash.
## @return 0 on success or when the install is verified current; 2 when the
##         downloaded bytes do not match the .sha256 sidecar (nothing is
##         extracted).
## @req REQ-PROD-003
## @version 2.14.8
def install(version: str | None = None, backend: str | None = None) -> int:
    """Install the engine tarball; return process-style exit code."""
    version = version or __version__
    backend = backend or _detect_backend()
    root = _install_root()
    print(
        f"entropic install-engine: version={version} backend={backend} " f"root={root}",
        file=sys.stderr,
    )
    root.mkdir(parents=True, exist_ok=True)
    with open(root / LOCK_NAME, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)  # one install into a root at a time
        return _install_locked(root, version, backend)


## @brief The install body, run under the root's lock (gh#219).
## @return install()'s exit code.
## @req REQ-PROD-003
## @version 2.14.8
def _install_locked(root: Path, version: str, backend: str) -> int:
    """Verify, or download, check, extract and stamp."""
    with tempfile.TemporaryDirectory() as tmp_str:
        tmp = Path(tmp_str)
        expected = _expected_sha256(version, backend, tmp)
        current, why = _verify_existing(root, expected, version, backend)
        if current:
            print("  already installed (stamp and library verified); skipping", file=sys.stderr)
            return 0
        print(f"  installing: {why}", file=sys.stderr)
        url = RELEASE_URL_TEMPLATE.format(version=version, backend=backend)
        tarball = tmp / "entropic.tar.gz"
        _download(url, tarball)
        actual = _sha256_of(tarball)
        if actual != expected:
            print(
                f"error: sha256 mismatch (expected {expected}, got {actual})",
                file=sys.stderr,
            )
            return 2
        _extract_to(tarball, root)
        stamp = {"version": version, "backend": backend, "sha256": expected}
        (root / STAMP_NAME).write_text(json.dumps(stamp) + "\n")
        print(f"  installed to {root / 'entropic'}", file=sys.stderr)
    return 0


## @brief `entropic install-engine` entry point. Optional --version / --backend.
## @return install() exit code, or 64 on an unrecognized argument.
## @req REQ-PROD-001
## @version 2.1.0
def main(argv: list[str] | None = None) -> int:
    """``entropic install-engine`` entry point. Optional --version / --backend."""
    args = list(sys.argv[1:] if argv is None else argv)
    version: str | None = None
    backend: str | None = None
    while args:
        flag = args.pop(0)
        if flag == "--version" and args:
            version = args.pop(0)
        elif flag == "--backend" and args:
            backend = args.pop(0)
        else:
            print(f"error: unknown argument {flag!r}", file=sys.stderr)
            return 64
    return install(version=version, backend=backend)

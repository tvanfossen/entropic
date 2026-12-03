# SPDX-License-Identifier: Apache-2.0
"""install-engine skips only an install that is really there (gh#219).

@brief The skip trusted a sha-only stamp file that says nothing about the
files on disk. A consumer got "already installed (sha256 matches); skipping"
for 2.13.2 with only librentropic.so.2.14.5 in lib/.
@version 2.14.8
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

_PY_SRC = Path(__file__).resolve().parents[2] / "python" / "src"
sys.path.insert(0, str(_PY_SRC))

from entropic import install_engine as ie  # noqa: E402

SHA = "c8ac" + "0" * 60


def _layout(root: Path, version: str) -> None:
    """Create the library a version installs.

    @brief Lay out root/entropic/lib/librentropic.so.<version>.
    @version 2.14.8
    """
    lib = root / "entropic" / "lib"
    lib.mkdir(parents=True, exist_ok=True)
    (lib / f"librentropic.so.{version}").write_text("")


def _stamp(root: Path, version: str, backend: str, sha: str = SHA) -> None:
    """Write the stamp an install leaves.

    @brief Write the version/backend/sha256 stamp.
    @version 2.14.8
    """
    root.mkdir(parents=True, exist_ok=True)
    (root / ie.STAMP_NAME).write_text(
        json.dumps({"version": version, "backend": backend, "sha256": sha})
    )


def test_matching_stamp_and_library_skips(tmp_path: Path) -> None:
    """@brief Stamp and library both match: the install is current.

    @version 2.14.8
    """
    _stamp(tmp_path, "2.13.2", "cuda")
    _layout(tmp_path, "2.13.2")
    ok, why = ie._verify_existing(tmp_path, SHA, "2.13.2", "cuda")
    assert ok, why


def test_matching_stamp_without_the_library_reinstalls(tmp_path: Path) -> None:
    """@brief The reported case: stamp matches, files are another version's.

    @version 2.14.8
    """
    _stamp(tmp_path, "2.13.2", "cuda")
    _layout(tmp_path, "2.14.5")
    ok, why = ie._verify_existing(tmp_path, SHA, "2.13.2", "cuda")
    assert not ok
    assert "librentropic.so.2.13.2" in why


@pytest.mark.parametrize(
    "stamp_version,stamp_backend",
    [("2.14.5", "cuda"), ("2.13.2", "cpu")],
)
def test_stamp_for_another_version_or_backend_reinstalls(
    tmp_path: Path, stamp_version: str, stamp_backend: str
) -> None:
    """@brief A stamp for another version or backend is not current.

    @version 2.14.8
    """
    _stamp(tmp_path, stamp_version, stamp_backend)
    _layout(tmp_path, "2.13.2")
    ok, _ = ie._verify_existing(tmp_path, SHA, "2.13.2", "cuda")
    assert not ok


def test_old_sha_only_stamp_reinstalls(tmp_path: Path) -> None:
    """@brief A pre-v2.14.8 sha-only stamp proves nothing about the files.

    @version 2.14.8
    """
    (tmp_path / ".entropic-engine-sha256").write_text(SHA + "\n")
    _layout(tmp_path, "2.13.2")
    ok, _ = ie._verify_existing(tmp_path, SHA, "2.13.2", "cuda")
    assert not ok


def test_omitted_version_resolves_to_the_wheel(monkeypatch: pytest.MonkeyPatch) -> None:
    """@brief `install-engine` with no --version installs the wheel's version.

    @version 2.14.8
    """
    seen = {}

    def fake_install(version=None, backend=None):
        seen["version"] = version or ie.__version__
        return 0

    monkeypatch.setattr(ie, "install", fake_install)
    assert ie.main([]) == 0
    assert seen["version"] == ie.__version__

"""Build the Doxygen site and fingerprint its JavaScript and CSS."""

import argparse
from hashlib import sha256
from pathlib import Path
import re
import subprocess
from urllib.parse import unquote, urlsplit


PROJECT_ROOT = Path(__file__).resolve().parent
FINGERPRINT = re.compile(r"\.[0-9a-f]{16}(?=\.(?:js|css)$)")
ASSET_LINK = re.compile(
    r"""(<(?:script|link)\b[^<>]*?\s(?:src|href|xlink:href)=)(["'])([^"']+)\2""",
    re.IGNORECASE,
)
SCRIPT_EXTENSION = re.compile(rb"""(["'])\.js\1""")
VERSION_PLACEHOLDER = b"__DOXYGEN_ASSET_VERSION__"
DYNAMIC_LOADERS = {"navtree.js", "search/search.js"}


def fingerprint_assets(html_dir):
    files = sorted(path for path in html_dir.rglob("*") if path.is_file())
    assets = {}
    digest = sha256()
    for path in files:
        if path.suffix not in {".js", ".css"} or FINGERPRINT.search(path.name):
            continue
        relative_path = path.relative_to(html_dir).as_posix()
        content = path.read_bytes()
        # Doxygen appends the extension when loading search and tree data.
        if relative_path in DYNAMIC_LOADERS:
            content, replacements = SCRIPT_EXTENSION.subn(
                rb"\1." + VERSION_PLACEHOLDER + rb".js\1", content
            )
            if not replacements:
                raise ValueError(f"Could not find the dynamic script extension in {path}")
        assets[path] = content
        digest.update(relative_path.encode("utf-8") + b"\0" + sha256(content).digest())

    if not assets or not (html_dir / "index.html").is_file():
        raise ValueError(f"Could not find the generated Doxygen site in {html_dir}")

    version = digest.hexdigest()[:16]
    for path, content in assets.items():
        if path.relative_to(html_dir).as_posix() in DYNAMIC_LOADERS:
            content = content.replace(VERSION_PLACEHOLDER, version.encode("ascii"))
        versioned_path = path.with_suffix(f".{version}{path.suffix}")
        if not versioned_path.exists() or versioned_path.read_bytes() != content:
            versioned_path.write_bytes(content)

    for path in files:
        if path.suffix not in {".html", ".svg"}:
            continue

        def version_link(match):
            prefix, quote, url = match.groups()
            parts = urlsplit(url)
            if parts.scheme or parts.netloc or parts.path.startswith("/"):
                return match[0]
            original = FINGERPRINT.sub("", parts.path)
            if (path.parent / unquote(original)).resolve() not in assets:
                return match[0]
            extension = Path(original).suffix
            versioned_url = parts._replace(
                path=f"{original[:-len(extension)]}.{version}{extension}"
            ).geturl()
            return f"{prefix}{quote}{versioned_url}{quote}"

        content = path.read_text(encoding="utf-8")
        updated = ASSET_LINK.sub(version_link, content)
        if updated != content:
            path.write_text(updated, encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--html-dir", type=Path, help="fingerprint an existing Doxygen HTML directory"
    )
    args = parser.parse_args()
    html_dir = args.html_dir or PROJECT_ROOT / "docs" / "html"
    try:
        if args.html_dir is None:
            subprocess.run(["doxygen", "Doxyfile"], cwd=PROJECT_ROOT, check=True)
        fingerprint_assets(html_dir.resolve())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()

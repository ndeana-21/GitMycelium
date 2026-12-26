"""Preview a GitMycelium version or prepare its CMake and changelog edits."""

import argparse
import re
import subprocess
from datetime import date
from pathlib import Path


def next_version(current, part):
    major, minor, fix = map(int, current.split("."))
    if part in ("major", "мажор"):
        return f"{major + 1}.0.0"
    if part in ("minor", "минор"):
        return f"{major}.{minor + 1}.0"
    return f"{major}.{minor}.{fix + 1}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("part", choices=("major", "minor", "fix", "мажор", "минор", "фикс"))
    parser.add_argument("--notes", type=Path, help="Apply the bump using these Markdown notes")
    args = parser.parse_args()

    cmake = Path("CMakeLists.txt")
    changelog = Path("CHANGELOG.md")
    project = cmake.read_text(encoding="utf-8")
    match = re.search(r"^project\(gitmycelium VERSION (\d+\.\d+\.\d+)(?=\s|\))", project, re.M)
    if not match:
        parser.error("Run from the GitMycelium repository root")
    current = match[1]
    version = next_version(current, args.part)
    if args.notes:
        if subprocess.run(["git", "diff", "--quiet", "HEAD", "--", cmake, changelog]).returncode:
            parser.error("Check the existing release edits before applying another bump")
        history = changelog.read_text(encoding="utf-8")
        first = re.search(r"^## \[([^]]+)\]", history, re.M)
        if not first or first[1] != current or f"## [{version}]" in history:
            parser.error("Check the existing changelog against the CMake version")
        notes = args.notes.read_text(encoding="utf-8").strip()
        if not notes or re.search(r"^## |^### Downloads\b", notes, re.M):
            parser.error("Provide release notes without a version heading or Downloads section")

        entry = f"""## [{version}] - {date.today().isoformat()}

{notes}

### Downloads

- **Linux x86_64:** `GitMycelium-{version}-x86_64.AppImage`.
- **macOS (Apple Silicon):** `GitMycelium-{version}-arm64.dmg`.
- **Windows x86_64:** `GitMycelium-{version}-windows-x86_64.zip`.

"""
        cmake.write_text(project[:match.start(1)] + version + project[match.end(1):], encoding="utf-8")
        changelog.write_text(history[:first.start()] + entry + history[first.start():], encoding="utf-8")
    print(version)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Checks the Markdown links between the repository's own pages: every target
exists, and so does the section after "#". Run from anywhere."""

import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def slug(heading):
    heading = re.sub(r"[`*]", "", heading.strip()).lower()
    return re.sub(r"[^\w\- ]", "", heading).replace(" ", "-")


def text(path):
    with open(os.path.join(REPO, path), encoding="utf-8") as f:
        return re.sub(r"```.*?```", "", f.read(), flags=re.S)


def main():
    listed = subprocess.run(
        ["git", "-C", REPO, "ls-files", "-z", "-co", "--exclude-standard", "*.md"],
        check=True, capture_output=True, text=True).stdout
    pages = {p: text(p) for p in listed.split("\0")
             if p and not p.startswith("third_party/")
             and os.path.isfile(os.path.join(REPO, p))}
    sections = {p: {slug(h) for h in re.findall(r"^#+ (.*)$", t, re.M)}
                for p, t in pages.items()}
    errors = []
    for page, body in pages.items():
        for link in re.findall(r"\]\(([^)\s]+)\)", body):
            if re.match(r"[a-z]+:", link):
                continue
            path, _, section = link.partition("#")
            target = os.path.normpath(
                os.path.join(os.path.dirname(page), path)) if path else page
            if not os.path.exists(os.path.join(REPO, target)):
                errors.append(f"{page}: {link}: no such file")
            elif section and section not in sections.get(target, ()):
                errors.append(f"{page}: {link}: no such section")
    for error in errors:
        print(error, file=sys.stderr)
    print(f"{len(pages)} pages, {len(errors)} broken links")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())

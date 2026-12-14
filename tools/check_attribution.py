"""Check Git identities and attribution in commits and PR metadata."""

import json
import os
import re
import subprocess
import sys

OWNER = "ReinierTutoriales <86568548+ReinierTutoriales@users.noreply.github.com>"
GITHUB_WEB = "GitHub <noreply@github.com>"
CREDIT = re.compile(
    r"^\s*(?:co-authored-by|claude-session)\s*:|🤖|"
    r"generated\s+(?:with|by)\s+[*_\x60\[]*(?:claude|codex|gemini|copilot|chatgpt|cursor)|"
    r"claude\.ai/code/session_",
    re.I | re.M,
)


def check(event):
    failed = False
    if "pull_request" in event:
        pr = event["pull_request"]
        for field in ("title", "body"):
            if CREDIT.search(pr.get(field) or ""):
                print(f"::error::PR {field} contains a tool credit or co-author trailer")
                failed = True
        revision = f"{pr['base']['sha']}..{pr['head']['sha']}"
    else:
        revision = event["after"]
        if event["before"] != "0" * 40:
            revision = f"{event['before']}..{revision}"

    # One history walk, with NUL separators so multiline messages stay intact.
    log = subprocess.check_output([
        "git", "log", "-z", "--format=%H%x00%an <%ae>%x00%cn <%ce>%x00%B",
        revision, "--",
    ]).decode("utf-8", errors="replace")
    fields = iter(log.removesuffix("\0").split("\0") if log else [])
    for sha, author, committer, message in zip(*[fields] * 4, strict=True):
        if author != OWNER or committer not in (OWNER, GITHUB_WEB):
            print(f"::error::{sha} unexpected author or committer")
            failed = True
        if CREDIT.search(message):
            print(f"::error::{sha} contains a tool credit or co-author trailer")
            failed = True
    return failed


if __name__ == "__main__":
    with open(os.environ["GITHUB_EVENT_PATH"], encoding="utf-8") as payload:
        sys.exit(check(json.load(payload)))

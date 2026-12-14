#!/usr/bin/env python3
"""Apply the macOS compatibility patches to the pinned runtime submodules."""

import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCHES = (
    ("lib/N64ModernRuntime", ".", "lib/N64ModernRuntime", "tools/macos_dependency_patches/n64modernruntime.patch"),
    ("lib/rt64", ".", "lib/rt64", "tools/macos_dependency_patches/rt64.patch"),
    ("lib/rt64/src/contrib/plume", "lib/rt64", "src/contrib/plume", "tools/macos_dependency_patches/plume.patch"),
)


def git(repo, *args):
    return subprocess.run(
        ["git", "-C", str(repo), *args],
        capture_output=True,
        text=True,
    )


def fail(message, result=None):
    print(message, file=sys.stderr)
    if result is not None:
        detail = result.stderr.strip() or result.stdout.strip()
        if detail:
            print(detail, file=sys.stderr)
    raise SystemExit(1)


def main() -> None:
    to_apply = []

    for repo_rel, parent_rel, gitlink_rel, patch_rel in PATCHES:
        repo = ROOT / repo_rel
        parent = ROOT / parent_rel
        patch = ROOT / patch_rel

        if not patch.is_file():
            fail(f"Missing macOS patch: {patch_rel}")

        expected_result = git(parent, "ls-tree", "HEAD", "--", gitlink_rel)
        if expected_result.returncode != 0:
            fail(f"Could not read the pinned submodule revision for {repo_rel}.", expected_result)
        gitlink = expected_result.stdout.split()
        if len(gitlink) < 3 or gitlink[1] != "commit":
            fail(f"{repo_rel} is not recorded as an initialized submodule in HEAD.")

        actual_result = git(repo, "rev-parse", "HEAD")
        if actual_result.returncode != 0:
            fail(f"{repo_rel} is not initialized. Clone with --recursive, then retry.", actual_result)
        expected = gitlink[2]
        actual = actual_result.stdout.strip()
        if actual != expected:
            fail(
                f"{repo_rel} is at {actual[:12]}, but this patch targets pinned revision "
                f"{expected[:12]}. Update the submodule or its patch before continuing."
            )

        patch_path = str(patch)
        check = git(repo, "apply", "--check", patch_path)
        if check.returncode == 0:
            to_apply.append((repo, patch_rel, patch))
            continue

        reverse_check = git(repo, "apply", "--reverse", "--check", patch_path)
        if reverse_check.returncode == 0:
            print(f"Already applied {patch_rel}")
            continue

        fail(
            f"Cannot apply {patch_rel}; the submodule has conflicting changes or the patch is outdated.",
            check,
        )

    for repo, patch_rel, patch in to_apply:
        apply = git(repo, "apply", str(patch))
        if apply.returncode != 0:
            fail(f"Failed to apply {patch_rel}.", apply)
        print(f"Applied {patch_rel}")


if __name__ == "__main__":
    main()

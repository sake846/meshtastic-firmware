---
name: commit-push
description: Commit and push requested changes in the Meshtastic firmware repository with a clean, reviewable diff and verified branch state.
---

# Commit and push

Use this workflow when the user asks to commit, push, or both. A request to implement or review code alone does not authorize creating a commit or pushing it.

## Workflow

1. Read `AGENTS.md` and `.github/copilot-instructions.md` for repository-specific requirements.
2. Run `git status --short --branch` and inspect the current branch and upstream. Review the full diff, including untracked files that belong to the requested change. Do not include unrelated user changes.
3. Run the repository formatter required by its instructions. If a formatter is unavailable on the host, do not substitute a whole-repository formatter or reformat unrelated files; report the limitation and use targeted formatting only when it is known to match the repository configuration.
4. Stage only the reviewed paths. Avoid `git add --all` when unrelated or unexplained changes exist.
5. Review the staged diff and summary. Run `git diff --cached --check`; resolve whitespace errors and confirm no generated files or forbidden documentation are staged.
6. Commit with a concise message describing the behavior or fix. Do not amend, rebase, reset, or otherwise rewrite history unless the user explicitly requests it.
7. Push the current branch to its configured upstream. Never redirect a feature branch to `main` or another branch without an explicit instruction.
8. Verify the push result, `git status --short --branch`, and the new commit at `HEAD`. Report the branch, commit, and any checks that could not run.

## Safety

- A user request to commit and push covers those actions for the intended, reviewed changes; do not ask for confirmation again.
- If the branch has no upstream, the remote target is ambiguous, or the staged diff includes unexplained changes, pause only that dependent action and explain the exact ambiguity.
- Never discard changes to make the tree clean. Preserve them and keep them out of the commit unless the user requested otherwise.
- Do not claim that a push succeeded until the remote and local branch state confirm it.

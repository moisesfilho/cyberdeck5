# ignore-task-notes

- Status: completed
- Date: 2026-12-04
- Risk profile: low
- Approved plan: `docs/agent-state/ignore-agent-state/planner.md` (updated
  after the user narrowed scope to subdirectories only)

## Objective and criteria

Ignore task-note subdirectories under `docs/agent-state/` while leaving
consolidated `docs/agent-state/<task>.md` records eligible for tracking.

- REQ-IGNORE-01: new files in task subdirectories are ignored by default.
- REQ-IGNORE-02: root consolidated records remain trackable; existing tracked
  files remain tracked and are not removed from the index.

## Result

Added `docs/agent-state/*/` to `.gitignore`. Updated `code-map.md` to describe
the boundary and explicit `git add -f` behavior for ignored note files.

## Changes

- `.gitignore`: task-note subdirectory ignore pattern.
- `code-map.md`: documentation of the note/record convention.

## Validation

Snapshot: HEAD `a8f51ea40e1990df7e80e355a09da1a459457abf` on `develop`, plus
task diff SHA-256
`8eba5d059eff58f233f208a375f9610c37de6948a921cfde50437aa99792c763`.

- `git check-ignore -v` and `--no-index`: new and nested note paths match the
  rule; root consolidated paths do not.
- `git add --dry-run`: a new root `.md` is eligible; a subdirectory note is
  rejected unless force-added.
- `git ls-files` compared with `git ls-tree`: all 37 tracked paths remain in
  the index and on disk. A tracked file under an ignored directory remains
  tracked and visible in `git status`.
- Mutation checks confirmed removing the rule exposes note files, broadening it
  to `docs/agent-state/` hides root records, and deleting a tracked file remains
  visible as a deletion.
- `git diff --check`: PASS.
- No host/build/device checks were applicable. Commit/push authorization was
  provided after the implementation and review.

## Decisions

The approved pattern applies only to immediate task subdirectories; root
consolidated records remain available for versioning. Existing tracked notes are
not automatically untracked. New ignored notes can be explicitly included with
`git add -f`.

## Residual risks

No permanent automated host test guards this `.gitignore` boundary; the tester
validated actual Git behavior with positive, negative, index, and mutation
checks. A preexisting modification to
`docs/agent-state/usb-sd-mass-storage/coder.md` was preserved and not part of
this task.

## References

- Role notes: `docs/agent-state/ignore-task-notes/{planner,coder,tester,reviewer}.md`
- `.gitignore`
- `code-map.md`

# haywire-audiocore

A plain C shared library (no Python API) that runs Haywire's realtime audio callbacks without
the GIL; `haybale-audio` loads it through cffi in ABI mode. It is not a Haywire library: there is
no haybale here, no `haywire share`, and no studio. Design: core's
`workbench/plans/2026-12-05-audio-c-callbacks-design.md` (going-haywire/haywire#323).

<!-- haywire:org-library:start -->
## Working in this repository

This is a going-haywire repository: it follows core's workflow, and its own rules are
*In a library* on core's contributing page
([docs/collaboration/contributing.md](https://github.com/going-haywire/haywire/blob/master/docs/collaboration/contributing.md#in-a-library)).
Read the workflow before the first branch, commit, push or `gh pr` command of any task: the
Farmhand bridge serves it as `farmhand://dev/collaboration/workflow.md`
(the file: `../haywire-repo/docs/collaboration/workflow.md`), and the hooks refuse a commit until
this session has. This repository's committed files (`.mcp.json`, `.claude/settings.json`,
`t3.json`) bring the workflow, its hooks and the bridge from core beside it, with nothing to
install. They are adapted by hand from `haywire init --org-files`, without its haybale parts:
the bridge runs from core's environment (`uv run --project ../haywire-repo`), since this
repository's own has no Haywire, and there is no studio script. Refresh them by hand.
<!-- haywire:org-library:end -->

# culse

Single-repo C11 (`culse-hub`, `culse-agent`) + Preact/TS (`web/`) project.

- Edit files and run Git on Windows; never run Git in WSL.
- Commits: never add AI/agent `Co-Authored-By` trailers or attribution lines; keep only human co-authors (`.githooks/commit-msg` enforces this; enable via `git config core.hooksPath .githooks`).
- Run Linux builds/tests/Docker via: `linux-task.ps1 -Mode build -Command '<cmd>'`
- Verify: `node scripts/lint_contracts.mjs`, `make all check-symbols test test-asan`, `pnpm --dir web exec tsc --noEmit && pnpm --dir web build` (`make static-alpine` at milestones).

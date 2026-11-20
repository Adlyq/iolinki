# MAINTENANCE.md

How this repository is maintained. The short version: **`own_dev` is the
mainline, and upstream is a read-only reference.**

## 1. Repository topology

```
origin   git@github.com:Adlyq/iolinki.git       # authoritative
upstream https://github.com/w1ne/iolinki.git    # read-only reference
mainline own_dev
```

Check the current lead/lag with
`git rev-list --left-right --count upstream/develop...HEAD`; do not treat the
numbers as a target.

## 2. Branch model

| Branch | Role |
| :--- | :--- |
| `own_dev` | maintained mainline. All work lands here; releases are tagged here. |
| `fix/*`, `feature/*` | short-lived topic branches cut from `own_dev`, merged back via PR. |
| `release/*` | release preparation cut from `own_dev`; source for `vX.Y.Z-rcN` tags. |
| `develop` | historical snapshot from before independent maintenance. Not a release branch and not a merge target. |
| `main` | does not exist on `origin`. Do not create it without an explicit policy change. |
| `backup/*` | local safety copies, never pushed as a shared branch. |

## 3. Development workflow

1. Cut a topic branch from `own_dev`.
2. Implement the change and its test. Update `CHANGELOG.md` under `[Unreleased]`
   when behaviour, a public interface or a build option changed.
3. Run the local checks:

   ```bash
   ./tools/gates.sh quick build test
   ./tools/gates.sh static docs package    # `all` runs every group
   ```

4. Open the PR against `own_dev` and wait for CI.
5. Squash or keep the logical commits as agreed in review; do not force-push a
   branch someone else fetched without coordinating.

`no-commit-to-branch` blocks `main`/`develop`. `own_dev` is not blocked, but
topic branches + PR keep the history reviewable.

### Getting started

```bash
git clone git@github.com:Adlyq/iolinki.git
cd iolinki
./tools/gates.sh quick          # CMake, a C compiler, Python 3 and cppcheck
```

`w1ne/iolinki` is the upstream reference used for comparison only; this
repository is maintained independently (section 6).

`./test_all.sh` runs the full local suite; `./tools/gates.sh all` adds the
compile matrix, the differential gate and the coverage/WCET/size floors. The
per-group commands are above and [TESTING.md](TESTING.md) defines the groups.

### Commit types

Commit messages follow [Conventional Commits](https://www.conventionalcommits.org/)
as `<type>(<scope>): <description>`, because the release notes derive from them:

| Type | Meaning |
| :--- | :--- |
| `feat` | new feature ("New Features") |
| `fix` | bug fix ("Bug Fixes") |
| `docs` | documentation only |
| `style` | formatting, white space, no code change |
| `refactor` | neither a fix nor a feature |
| `test` | tests added or corrected |
| `chore` | maintenance, build scripts |

Examples: `feat(dll): implement M-sequence Type 2_V support`,
`fix(isdu): ...`, `docs(readme): ...`.

### Reporting issues

File an issue at `https://github.com/Adlyq/iolinki/issues` with the description,
the reproduction steps, the expected versus actual behaviour and the relevant
logs.

## 4. Conventions

Style rules that a reviewer will enforce. `AGENTS.md` carries the short list
(prefixes, `snake_case`, `_t` suffix, Doxygen on the public API, the pinned
clang-format, Conventional Commits); the details below are the ones that need
more than a line.

### Language and analysis

C99 (ISO/IEC 9899:1999), with a few test targets on C11 for `_Static_assert`.
`src/` stays portable: no OS-specific calls, no compiler warnings. MISRA C:2012
is a code-level guideline, not a gate: `tools/gates.sh static` runs
cppcheck with `--enable=warning,style,performance,portability
--error-exitcode=1`, and the MISRA addon is a manual review aid
(`cppcheck --addon=misra` on the files you touched) whose pre-existing findings
make it useless as a pass/fail check.

Every behaviour change needs a unit test (CMocka), `src/` has an enforced
coverage floor (`tools/coverage.sh --check`), and a major feature also needs a
full-stack integration test.

### Formatting

`clang-format` is pinned to 23.1.1 and reads the repository `.clang-format`
(Google base, 4 spaces, 100 columns); `tools/gates.sh quick` fails if a file is
not formatted with that pinned version.

### Doxygen

Every public function and structured type in `include/` carries a comment block:

```c
/**
 * @brief Brief description of the function.
 * @param param_name Description of the parameter.
 * @return Description of the return value.
 */
```

### Ownership, lifetime and nullability

C has no borrow checker, so the header is the contract:

- **Borrow is the default.** A pointer parameter is borrowed for the call unless
  documented otherwise; the stack does not retain it.
- **Retained pointers say so.** Anything kept beyond the call
  (`iolink_device_config_t`, `device_info`, `storage`, the PHY vtable and its
  `self`) states "must outlive the context" in its Doxygen.
- **Borrowed views state their expiry** — a returned pointer the caller does not
  own names its invalidation point (for example "valid until the next
  `rx_frame()` call").
- **Direction tags are mandatory** for pointer parameters: `@param[in]`,
  `@param[out]` or `@param[in,out]`.
- **Nullability: non-null by default.** Each header opens an
  `IOLINK_ASSUME_NONNULL_BEGIN`/`END` region, so an unmarked pointer is required.
  `IOLINK_NULLABLE` marks the cases where NULL is meaningful: an optional hook,
  "no application table", an output the caller may skip, or "not found". A
  defensive `if (p == NULL) return err;` is a fallback for a caller bug, not a
  contract, so the parameter stays non-null. `IOLINK_NONNULL` is only written for
  nested pointer types, which the pragma does not infer. A pointer the callee
  *reads* stays non-null even when the paired length can be 0. The exceptions are
  NULLs that *are* states the interface defines — an unbound diagnosis registry
  answers DeviceStatus 0, and `iolink_ds_serialize(out = NULL)` measures only —
  and the application context (`iolink_app_t *`), which every hook must tolerate
  as NULL. The region must be unconditional and the header must include
  `"iolinki/types.h"`; `tools/check_nullability.sh` fails the `quick` group
  otherwise. Tests reach a defensive guard through `TEST_NULL(type)`
  (`tests/test_null.h`), which documents "this call breaks the contract on
  purpose".
- **No universal pointers.** Name the type or declare an opaque one
  (`iolink_tiol112_board_t`); `void *` is reserved for interfaces that cannot
  name a type and every such use carries `IOLINK_OPAQUE` plus the reason.
- **Context rules are part of the contract.** Say whether a callback runs in the
  main context or the data ISR, and whether re-entering the API is allowed.
- **Getter contexts are `const`** unless the call updates state the caller owns.

Implementation-level buffer ownership stays in [CODE_FLOW](CODE_FLOW.md) and is
linked, never duplicated.

## 5. Releases

Releases are tagged from `own_dev` once CI is green:

```bash
git fetch origin
git switch own_dev
git pull --ff-only
git tag -a vX.Y.Z -m "Release version X.Y.Z"
git push origin vX.Y.Z
```

There is no `main` promotion step and no back-merge.

Versioning: any public-interface change bumps `MAJOR` (there is no
compatibility window), `MINOR` adds functionality without changing existing
declarations, and `PATCH` fixes behaviour. Release candidates are tagged `vX.Y.Z-rcN`
from a `release/X.Y.Z` branch cut from `own_dev`; the final tag is pushed from
`own_dev` once CI is green. The release workflow builds **Debug with coverage**
and publishes source, example binaries, SBOMs (CycloneDX + SPDX) and SHA256
checksums; a local `Release` build is only an optimisation sanity check, not
what produces the artifacts. If a tag fails in CI, delete it locally and on the
remote, fix on `own_dev`, and re-tag.

## 6. Relationship with upstream

`upstream/develop` is a reference implementation, not a branch to converge on.
Never merge or rebase onto it: this branch carries a different transport (ISR
two-pump only), a different NVM/storage backend, and spec corrections upstream
may not have adopted. A merge would reintroduce removed APIs
(`src/frame.c`, `phy->send`/`phy->recv_byte`) and the
IOLINK_PHY_FEATURE_ISR_PUMP build switch (which this branch does not define),
and silently drop behaviour.

### Adopting an upstream change

1. Read the upstream commit and the spec section it claims to implement
   (`git show upstream/develop -- <path>`, then check the bundled V1.1.5 PDF).
2. Decide whether the behaviour is already present, spec-mandated, or
   fork-private. `CHANGELOG.md` records what has already been adopted.
3. Re-implement the behaviour against **this** codebase — do not copy a diff.
   Upstream's context layout, storage API and transport differ.
4. Add or extend a regression test in `tests/`.
5. Record it in `CHANGELOG.md`, which is the only divergence record.

### Sending a fix upstream

Still possible and encouraged for self-contained spec corrections:

- one behaviour per PR, based on upstream's current `develop` API;
- include the spec table/clause and a test;
- do not bundle the fork-private transport, storage backend, or example ports;
- keep the local implementation independent of whether the PR is accepted.

## 7. Documents and their status

| Document | Status |
| :--- | :--- |
| `AGENTS.md` | current; agent rules for this repo |
| `docs/MAINTENANCE.md` | current; this file (workflow, conventions, releases, upstream) |
| `docs/API_INTEGRATION.md` | current; API reference and integration guide |
| `docs/PORTING.md` | current; platform bring-up, memory budget, RTOS |
| `docs/STORAGE.md` | current; application-owned persistence and Data Storage |
| `docs/TESTING.md` | current; test groups and gates |
| `docs/SPEC_CONFORMANCE.md` | current; feature -> implementation -> test matrix |
| `docs/CODE_FLOW.md` | current; main-loop/ISR call flow and ownership |
| `docs/feature-trimming.md` | current; compile-time switches and capacity overrides |
| `docs/security/THREAT_MODEL.md`, `docs/security/CRA.md` | current; security analysis and CRA scope |

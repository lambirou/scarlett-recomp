# Contributing to scarlett-recomp

You can contribute a hardware result, a source-built failing case, a documentation fix or a patch from an x64 Windows PC. The shared regression suite runs with public tools and fixtures built from this repository.

Keep public project wording title-neutral. Refer to the platform, component or fixture when describing a result.

## Find and claim a task

1. Search the issue tracker for the test name or observed behavior. Issues labeled **good first issue** have a small first step. **help wanted** marks work that can proceed independently.
2. For an existing task, comment with the part you plan to test and your environment. If you expect to change a shared interface, name it in your claim and link any issue or PR you depend on or overlap with. For example, two changes to the same call translator can share a fixture and agree which lands first. Multiple adapters can be tested in parallel. For a new investigation, open a research task with a question, reproducible inputs and a completion condition. Small fixes can start with a PR.
3. If another contributor takes over, leave the commit, last command, observed result and next unanswered question on the issue. A maintainer can use the assignee field to record ownership of a patch.

## Build and test

Use the [standalone GPU check](tools/gpu-check/README.md) and attach the generated Markdown to an issue in this repository.

For build failures, open a [build bug report](https://github.com/lambirou/scarlett-recomp/issues/new?template=bug_report.yml) with the commit, toolchain, first failing command and diagnostic.

Start with the [first build](README.md#first-build). Create the Python environment before configuring to include the script-path host and Python-driven script, texture, shader and PE checks. List the tests registered in your environment with `ctest --preset dev -N`, then run the closest group from the [experiment table](README.md#choose-an-experiment). Use `--no-tests=error` when checking a new filter so an empty selection fails. Run GPU tests serially when verifying results on a local adapter or WARP. Parallel runs compete for the same adapter or host resources and can time out; rerun such a test by itself. Pure-Python checks can run in parallel.

| Location | What to work on |
|---|---|
| `src/` | Windows runtime implementations and their observable behavior. |
| `tests/` | C++, HLSL and generated-input fixtures. Tests ending in `_warp` use the software adapter. Those ending in `_hardware` use a physical GPU. |
| `tools/` | Build setup and offline metadata tools. The PE fixtures live in `tests/intake/`. |
| `docs/experiments.md` | Older measured results, assumptions and reproduction commands. New notes go in `docs/experiments/<topic>.md`. |
| `tests/cmake/` | One `<family>.cmake` file per test family or pull request; [CMakeLists.txt](CMakeLists.txt) includes each. See [its README](tests/cmake/README.md). |

Run the focused tests for your change and the [local CI checks](#local-ci). Include the commands and results in your PR.

Contributors supply physical GPU coverage. Record the commit, adapter and driver, Windows version, test names and debug-layer status. Include the feature tier or wave width when relevant. Report capability skips separately from passes and failures.

## Local CI

Run these commands from the checkout root in PowerShell 7.4 or newer on x64 Windows.
Use Visual Studio's C++ desktop workload with MSVC, the Windows SDK with DXC,
CMake and CTest 3.29 or newer, Ninja, Git, and Python 3.11 or newer.

### Set up the shell and dependencies

Use the same shell for setup and the checks below. The strict SPIR-V setting
makes missing tools and bridge test skips fail. The configure arguments select
the pinned binaries even if CMake previously found a different SPIR-V toolchain.

```powershell
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$python = "$PWD/out/pe-env/Scripts/python.exe"
if (-not (Test-Path -LiteralPath $python)) {
    python -m venv out/pe-env
}
& $python -m pip install -r requirements-dev.txt
.\tools\dev.ps1
.\tools\setup-spirv-tools.ps1
$env:X2W_REQUIRE_SPIRV_TOOLS = '1'
$spirv = "$PWD/out/tools/spirv/bin"
$spirvArgs = @(
    "-DSPIRV_WINDOW_AS=$spirv/spirv-as.exe"
    "-DSPIRV_WINDOW_VAL=$spirv/spirv-val.exe"
    "-DSPIRV_WINDOW_CROSS=$spirv/spirv-cross.exe"
)
```

The commands use dedicated build directories under `out/build/`. If you
renamed or moved the checkout, use new directories because CMake caches absolute
paths, including in dependency builds.

### Pull request checks

Build the targets and select the tests from the `pr` presets. Some CTest
versions, including 3.31.6, reject the long test filter with
`Too many parentheses`. PowerShell applies the same filter and hands CTest the
selected names. The JUnit check requires every SPIR-V bridge test on WARP to pass.

```powershell
$build = "$PWD/out/build/local-ci-dev"
cmake --preset dev -B $build @spirvArgs
$presets = Get-Content -Raw CMakePresets.json | ConvertFrom-Json
$targets = ($presets.buildPresets | Where-Object name -eq 'pr').targets
$filter = ($presets.testPresets | Where-Object name -eq 'pr').filter.include.name
cmake --build $build --target $targets
$tests = ctest --test-dir $build --show-only=json-v1 | Out-String | ConvertFrom-Json
$names = $tests.tests.name | Where-Object { $_ -cmatch $filter }
if (-not $names) {
    throw 'The PR filter matched no CTest tests.'
}
$names | Set-Content -Encoding ascii "$build/pr-tests.txt"
ctest --test-dir $build --tests-from-file "$build/pr-tests.txt" --parallel 1 --no-tests=error --output-on-failure --output-junit "$build/pr-results.xml"
& $python -B tests/spirv_window/require_warp_results.py "$build/pr-results.xml"
```

For a PR targeting `cpp-migration`, also check direct DXIL generation.

```powershell
cmake --build $build --target compile_dxil
ctest --test-dir $build --no-tests=error --output-on-failure -R '^native_dxil_llvm_ident_controls$'
```

### Full Debug and Release checks

Run the non-hardware suites in Debug and Release (/O2) and smoke-test the
standalone GPU package. Run GPU tests serially to avoid adapter contention.
The build trees contain separate JUnit reports, and the ZIP and SHA-256 file
are written to `out/gpu-check/`.

```powershell
foreach ($preset in 'dev', 'release') {
    $build = "$PWD/out/build/local-ci-$preset"
    cmake --preset $preset -B $build @spirvArgs
    cmake --build $build
    ctest --preset $preset --test-dir $build --parallel 1 --no-tests=error -E '_hardware$' --output-junit "$build/results.xml"
    & $python -B tests/spirv_window/require_warp_results.py "$build/results.xml"
}
.\tools\package-gpu-check.ps1
```

### Instruction coverage report

Use the full Debug run's JUnit report and matching records, or run just the
coverage fixtures with the `coverage` preset. The preset includes x64 and shader
fixtures and excludes physical GPU variants.

```powershell
$build = "$PWD/out/build/local-ci-dev"
cmake --preset dev -B $build @spirvArgs
cmake --build $build
ctest --preset coverage --test-dir $build --parallel 1 --no-tests=error --output-junit "$build/coverage-results.xml"
& $python -B tools/form_coverage.py "$build/coverage-results.xml" --records "$build/form_coverage" --json out/coverage/coverage.json
$revision = git rev-parse --short HEAD
$windows = [Environment]::OSVersion.Version
& $python -B tools/coverage_svg.py out/coverage/coverage.json out/coverage/dashboard.svg --source "$revision, Windows $windows, WARP"
```

Use `"$build/results.xml"` instead of `"$build/coverage-results.xml"` when
generating the report from the full Debug run.

## Share a reproducible finding

To register a new translated CPU fixture for the coverage dashboard, put
`; coverage: source cpu_your_test` on the first line of its MASM file. Name the
CTest that actually compares the translation. For macro-generated instructions,
use `; coverage: record cpu_your_test` and have the test emit the decoded forms
through `FORM_COVERAGE_RECORD`. Existing registrations still work.

To find instruction forms without a passing fixture in a measured run, use its
CTest JUnit file and matching records directory:

```powershell
python tools/form_coverage.py results.xml --records out/build/dev/form_coverage --gaps gfx1013
```

The TSV lists one row per uncovered reference form, sorted by group and mnemonic.
Choose `gfx1013`, `gfx1030`, or `x64_zen2`. A `skipped` row has evidence from a
skipped fixture. An `observed_without_pass` row appears in fixture evidence but
has no passing or skipped fixture. An `unobserved` row has no matching evidence
in the supplied measurement. A partial run can therefore list forms exercised
elsewhere. Check current fixtures and open PRs before choosing a form to work on.
Use the records directory of the preset that produced the JUnit file, for example
`out/build/release/form_coverage` for a `release` run. The tool exits with status
2 if that directory does not exist, and warns on stderr if none of its records
was written during the JUnit run, since no record-mode or shader form then counts.

For `gfx1013` and `gfx1030`, the chart counts only the passing fixtures of
`tools/pixel_aot.py` and the direct-compute path (the `pixel_aot_*` and
`compute_store_aot_*` tests), because only those fixtures write records. An
`unobserved` gfx form is one that those fixtures have not covered. It does not
mean that no translator in the repository lowers it.

Use original source, synthetic inputs or a public sample with its revision and license. Store local inputs in `game-files/` and generated output in `out/`. Keep game files, distribution links, SDK redistributables and dumps out of issues, PRs and Git. Remove personal paths and credentials from logs.

State what the test measured and which behavior remains a hypothesis. For example, a BVH report can identify the first differing ray and give the CPU, shader and DXR hit distances. If several primitives coincide, describe which IDs are valid. Claims about the inspected build should identify their source. A passing fixture supports the behavior under test; full-game startup requires its own execution evidence.

For findings from a local installation, share a limited observation such as a count or a comparison of two verified values. Describe how the values were checked. For a replay, identify who supplied the input event. For a decoder, say whether it verified a prefix, a full block or rendered pixels. Provide a source-built fixture where possible so other contributors can reproduce the check.

## Submit and review a patch

Create a topic branch from current `main` in your fork. In the PR description, say which task or milestone the change advances, or which independent problem it solves. Link related issues with `Refs #123` and name any PR that must land first. Use `Fixes #123` when the patch meets that issue's completion condition. Keep the PR focused on one reviewable behavior and include the exact test command and result. Submit original contributions under the [MIT License](LICENSE) and preserve applicable third-party notices.

Use `<area>: <summary>` for new pull request titles. Keep the area lowercase and write the summary in the imperative. The areas are `cpu`, `gpu`, `shader`, `ffx`, `textures`, `script`, `pe`, `runtime`, `tooling`, `docs`, `ci`, `build` and `meta`. For example:

```text
cpu: reject branches into instruction interiors
bcpack: add a stride-6 lane diagnostic
docs: update the Windows build instructions
```

Do not rename existing pull requests or issues. Issue titles remain free-form; the issue forms and labels carry the classification. A title check is not enforced by a bot in this change.

When a PR changes a public capability or build requirement, update the relevant README row or first-build step in that PR. Put reproduction details in `docs/experiments.md`. Link an existing issue for unresolved behavior, or open one if another contributor can test it. The release tag identifies the exact standalone package a hardware reporter used.

### Who reviews and merges a PR?

The repository maintainer coordinates reviews. Route each PR by the behavior it changes.

| Change | Who reviews it | What to check |
|---|---|---|
| CPU translation or PE loading | CPU Reviewer | Instruction semantics, calling conventions, loader behavior, and comparisons with the original fixture. |
| Shader translation or GPU compatibility | GPU Reviewer | Generated DXIL, D3D12 behavior, and relevant WARP or hardware results. Check that capability skips are reported separately. |
| A shared CPU/GPU interface | Both reviewers, each on their side of the interface | Verify that the producer and consumer agree. Bring changes to the interface contract, compatibility guarantees, or overall architecture to the owner for a decision. |
| Documentation, hardware reports, or independent build fixes | A Maintainer familiar with the change | Check the source, original log, or reproduction command as appropriate. |

To accept a review invitation, reply on the PR. Reproduce the smallest relevant case, check the origin of new fixtures, and compare behavior before and after the change. Give your verdict and the commit you reviewed. If you request a change, follow up on the author's next revision and say whether it addresses the finding. While an invitation is pending, the Maintainer can review or find another reviewer. Independent PRs continue in parallel.

To check that a PR's tests cover its change, try a mutation: make a one-line edit to the new code that should change a result (invert a comparison, change a constant, drop a branch), rebuild, and run the tests the PR adds, changes or names in its verification. First run the same tests on the PR head without the edit, GPU tests serially: the edit counts as caught only if a test fails that passes in that first run. A build error is not a catch, and an edit that cannot change any result proves nothing. Report an edit that still passes with its exact form (`file:line`, old and new text) and a case that would catch it. Keep the edit local. Authors can list the edits they tried under Verification.

The Maintainer uses the reviewer's verdict and the recorded local verification for the current head. Merge through the PR when the checks pass and all review conversations are resolved. Record remaining follow-up work in a linked issue.

The [code of conduct](CODE_OF_CONDUCT.md) applies to issues and reviews. Use the [security reporting instructions](SECURITY.md) for a vulnerability in project code or release tooling.

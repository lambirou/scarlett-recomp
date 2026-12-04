# Regression guard for startup_stubs coverage

The `startup_stubs` test is the source-built control for the startup
stand-ins. The guard introduced for #1149 checks that the fixture remains
registered and selected by the full Debug and Release test presets.

## What the check verifies

- `startup_stubs` runs `tests/startup_stub_check.py` and has no off-by-default
  option gate or `WILL_FAIL` property. CMake requires the fixture Python
  interpreter to register it.
- The `dev` and `release` presets include the test. The `pr` preset is a smoke
  subset, so the guard reports whether it selects the test.
- Self-mutations in scratch copies remove the registration, add a Debug include
  filter, or add a Release exclude filter. The guard must catch all three.

The [local CI procedure](../../CONTRIBUTING.md#local-ci) uses the full-suite
presets for Debug and Release. To run the guard from the repository root after
configuring a build, use one of the commands below.

```powershell
ctest --preset dev --no-tests=error -R '^startup_stubs_ci_check$' --output-on-failure
.\out\pe-env\Scripts\python.exe -B tests/startup_stubs_ci_check.py --build-dir out/build/dev
```

The second command also verifies that CTest lists both the fixture and its guard.

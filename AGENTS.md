# Repository Guidelines

## Project Structure & Module Organization

- `src/`: DLL lifecycle and `user_hooks.cpp` extension points. Shared services are in `src/core/`, tool panels in `src/panels/`, and rendering in `src/ui/`.
- `il2cpp_core/`: reflection/hooks and the standalone `tools/selftest.cpp` regression test.
- `third_party/imgui/`: patched ImGui 1.91.0 sources. `config/mod.ini.example` contains sample settings; `docs/` covers setup, architecture, pitfalls, and injector ABI.

## Build, Test, and Development Commands

Use PowerShell (`pwsh`) from the repository root. Install mingw-w64 at `D:/mingw64` or set `$env:MINGW`; put its `bin` directory on `PATH` for CMake.

- `.\build.ps1`: incrementally build `il2cpp_mod.dll`.
- `.\build.ps1 -Clean`: remove generated outputs and rebuild.

With CMake installed, build and run the offline test:

```powershell
cmake -S il2cpp_core -B build/core -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DIL2CPP_BUILD_TESTS=ON
cmake --build build/core
.\build\core\il2cpp_selftest.exe
```

To run locally, configure `src/mod_config.h`, follow `docs/injector-abi.md`, and press INSERT in the target application.

## Coding Style & Naming Conventions

Use C++17 (C11 for platform C), four-space indentation, and surrounding brace placement. Match `snake_case` filenames, `Ark*` helpers, `Mod_*` callbacks, `MOD_*` constants, and `g_` globals. Preserve LF endings. No formatter or linter is configured.

## Testing Guidelines

No unit-test framework, CTest registration, or coverage threshold is configured. Extend `il2cpp_core/tools/selftest.cpp` with descriptive `Target*`/`Detour*` pairs; require `RESULT: PASS` and exit code 0. For runtime changes, check overlay, reflection, hot reload, and exit cleanup. Follow `README.md` checks for DLL imports and absence of emutls.

## Runtime Constraints

Preserve zero static TLS, static linkage, disabled exceptions/RTTI, and `IL2CPP_CORE_NO_STL`. Avoid STL containers, `std::thread`, `thread_local`, and nontrivial function-local statics in the payload. Use Win32 synchronization and existing task queues; dispatch Unity object creation through `ArkTaskPostMain`. Preserve vendored DX11 patches.

## Commit & Pull Request Guidelines

History uses short, descriptive Chinese summaries without a mandatory prefix. Keep commits focused. PRs should explain behavior, link related issues, list build/test results and runtime checks, and include screenshots for UI changes. Update relevant docs; exclude build artifacts, logs, and local configuration.

After each completed task, commit and push to GitHub; create a repository if no remote exists.

# PEP 848 GC plugin

The DLL contains both PEP 848 collectors, `incremental` and `legacy`.
It uses the private GC ABI of the sibling `plugable-gc` CPython worktree.
Build the host and the DLL with the same configuration. The commands below
use Windows x64, Visual Studio 2022 and a GIL-enabled host.

Run from the directory containing both projects.

```powershell
.\plugable-gc\PCbuild\build.bat -p x64 -c Debug --no-tkinter
.\plugable-pep848\build.bat Debug

$python = '.\plugable-gc\PCbuild\amd64\python_d.exe'
$collector = (Resolve-Path .\plugable-pep848\build\pep848_gc_d.dll).Path
& $python -S -X "gc-path=$collector" -c "import gc; print(gc._collector)"
& $python -S -X "gc-path=$collector" -X gc=legacy -c "import gc; print(gc._collector)"

$env:PYTHON_TEST_GC_PLUGIN = $collector
& $python -m unittest -v test.test_gc_plugin
```

With no DLL configured, CPython uses its built-in collector.
You can select it explicitly with `-X gc=default`. An absolute DLL path
selects `incremental` by default. Pass `-X gc=legacy` alongside the DLL
path to select the legacy collector. With a DLL active, `gc._collector` reports the
name and `gc._collector_library` reports the loaded path.

Both collectors schedule GC using gross allocation bytes and run regional
collection in the DLL. The host provides object tracking, reachability,
weakref and finalizer operations, and statistics. The `ms-incremental-gc`
worktree is the source of the collector policies. The prototype supports sized
allocation notifications. Descriptors that request sized deallocation
notifications are rejected at startup.

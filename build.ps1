# Conduit SKSE plugin build (Release WITH a PDB, one build dir). Run from any shell; VS 2022 Build Tools + vcpkg.
# The PDB is always built (symbolized crash logs, profilers that need function addresses). /Zi and
# /DEBUG do not change codegen; /OPT:REF,ICF are set explicitly because /DEBUG alone flips their default off. Deploy
# THIS dll with THIS pdb, or the pair mismatches. Merged from SkyLink's _build_plugin.ps1 + _build_plugin_pdb.ps1.
# plugin\extern\CommonLibSSE-NG must hold a CommonLibSSE-NG checkout (see README: Building).
$ErrorActionPreference = "Stop"
if (-not $env:VCPKG_ROOT) { $env:VCPKG_ROOT = "C:\vcpkg" }
$cmakeBin = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
if (Test-Path $cmakeBin) { $env:PATH = "$cmakeBin;$env:PATH" }
Set-Location (Join-Path $PSScriptRoot "plugin")
if (-not (Test-Path "extern\CommonLibSSE-NG\CMakeLists.txt")) { throw "plugin\extern\CommonLibSSE-NG missing: clone CommonLibSSE-NG there (see README: Building)" }
# TES::ForEachReferenceInRange crashed three times (stale worldspace pointer): Helpers::EachLoadedRef instead
$bad = Select-String -Path src\*.cpp, src\*.h -Pattern '(tes|TES::GetSingleton\(\))\s*->\s*ForEachReferenceInRange'
if ($bad) { throw "TES::ForEachReferenceInRange crashes, use Helpers::EachLoadedRef: $($bad -join '; ')" }
cmake --preset default "-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG /Zi" "-DCMAKE_SHARED_LINKER_FLAGS_RELEASE=/DEBUG /OPT:REF /OPT:ICF /INCREMENTAL:NO"
if ($LASTEXITCODE -ne 0) { throw "configure failed ($LASTEXITCODE)" }
# two DLLs. Vahlok_Conduit.dll (host) -> <mod>\SKSE\Plugins\; Vahlok_ConduitLogic.dll + .pdb ->
# <mod>\SKSE\Plugins\Vahlok_Conduit\ (a subfolder, so SKSE does not load it as a plugin). A logic-only change can be
# deployed while the game runs (overwrite the logic DLL, then reload_logic); a host change needs the game closed.
cmake --build build --config Release --target Vahlok_Conduit Vahlok_ConduitLogic
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
Get-ChildItem build\Release\Vahlok_Conduit.*, build\Release\Vahlok_ConduitLogic.* | Select-Object Name, Length, LastWriteTime

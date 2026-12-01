Precision Animal Excluder 1.3.0
===============================

Targets: Skyrim AE 1.6.1170 and 1.7.99 (Address Library, version independent).
Requires: SKSE, Address Library for SKSE Plugins, Precision.

Built against CommonLibSSE-NG 6.7.0 at C:\dllmaker\CommonLibSSE-NG
(taken from the CommonLibSSEPath_NG environment variable when it is set).

One build folder only: build
Output: build\Release\PrecisionAnimalExcluder.dll and .pdb

Build (Developer Command Prompt for VS 2022), one line at a time:
  cd /d C:\dllmaker\PrecisionAnimalExcluder
  cmake --preset vs2022-windows
  cmake --build build --config Release

Log: Documents\My Games\Skyrim Special Edition\SKSE\PrecisionAnimalExcluder.log

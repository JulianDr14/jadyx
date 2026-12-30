# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later
# Moving games between volumes: copy, check, records, then delete.
$ErrorActionPreference = 'Stop'
$moveGate = New-Item -ItemType Directory -Force build-uwp/file-move-gate
$moveVs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$moveVs) { throw 'MSVC not found' }
$moveCommands = @(
    '@echo off',
    ('call "' + $moveVs + '\VC\Auxiliary\Build\vcvarsall.bat" x64'),
    'if not "%errorlevel%"=="0" exit /b 1',
    'cl /nologo /O2 /MD /std:c++20 /EHsc /utf-8 /Zc:preprocessor /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0A00 /I src tools\xbox\tests\file-move.cpp src\jadyx\storage\file_move.cpp src\common\cityhash.cpp /Fo:build-uwp\file-move-gate\ /Fe:build-uwp\file-move-gate\file-move.exe',
    'if not "%errorlevel%"=="0" exit /b 1',
    'build-uwp\file-move-gate\file-move.exe',
    'if not "%errorlevel%"=="0" exit /b 1'
)
Set-Content "$($moveGate.FullName)/build.cmd" $moveCommands -Encoding ascii
& "$env:SystemRoot\System32\cmd.exe" /d /c "$($moveGate.FullName)\build.cmd"
if ($LASTEXITCODE -ne 0) { throw 'File move gate failed' }

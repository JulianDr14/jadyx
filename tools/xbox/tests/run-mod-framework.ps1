# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later
# The mod manager's archive, installer, manifest, conflict and plugin loader tests, paths past
# Windows' 260 characters, and the emulated SD card with mods on top. Links objects and libraries
# an earlier app build left in -BuildDir.
param([string]$BuildDir = 'build-uwp-nolto')
$ErrorActionPreference = 'Stop'
$modsRoot = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
Push-Location $modsRoot
try {
    $modsOut = "$BuildDir\test-results\mod-framework"
    New-Item -ItemType Directory -Force $modsOut | Out-Null
    $modsVs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (!$modsVs) { throw 'MSVC not found' }
    $modsCache = Get-Content "$BuildDir\CMakeCache.txt"
    $modsSource = { param($name) ($modsCache | Where-Object { $_ -match "^CPM_PACKAGE_${name}_SOURCE_DIR:INTERNAL=" } | Select-Object -First 1) -replace '^[^=]*=', '' }
    $modsArchive = (& $modsSource 'libarchive') + '/libarchive'
    $modsJson = & $modsSource 'nlohmann_json'
    if (!$modsJson) { $modsJson = (Get-ChildItem .cache/cpm/nlohmann_json -Directory | Select-Object -First 1).FullName }
    $modsFmt = & $modsSource 'fmt'
    $modsBoost = Get-ChildItem '.cache/cpm/boost' -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
    $modsBoostIncludes = (Get-ChildItem "$($modsBoost.FullName)/libs" -Directory | ForEach-Object { '/I "' + $_.FullName + '\include"' }) -join ' '
    $modsArchiveLibs = "$BuildDir\externals\libarchive\archive_read.lib $BuildDir\_deps\zlib-build\zs.lib $BuildDir\_deps\zstd-build\lib\zstd_static.lib $BuildDir\_deps\xz-build\lzma.lib bcrypt.lib advapi32.lib"
    $modsVfs = "$BuildDir\src\core\CMakeFiles\core.dir\file_sys"
    $mods = 'src\jadyx\mods'
    # The mod code reaches the host through common/fs/path_util (HostPath): its source, with the
    # rest of common from the app build.
    $modsCommon = "$BuildDir\src\common\common.lib $BuildDir\_deps\fmt-build\fmt.lib WindowsApp.lib ntdll.lib shell32.lib ole32.lib"
    $modsPaths = 'src\common\fs\path_util.cpp'
    $modsTests = @(
        @{ Name = 'mod-layout'; Files = "$mods\mod_layout.cpp"; Link = '' },
        @{ Name = 'mod-missing'; Files = ''; Link = '' },
        @{ Name = 'mod-manifest'; Files = "$mods\mod_manifest.cpp"; Link = '' },
        @{ Name = 'mod-analysis'; Files = "$mods\mod_inspect.cpp $modsPaths"; Link = $modsCommon },
        @{ Name = 'mod-installer'; Files = "$mods\mod_installer.cpp $mods\mod_archive.cpp $mods\mod_layout.cpp $mods\mod_manifest.cpp $modsPaths"; Link = "$modsArchiveLibs $modsCommon" },
        @{ Name = 'mod-framework'; Files = "$mods\mod_framework.cpp $mods\mod_inspect.cpp $modsPaths"; Link = $modsCommon },
        @{ Name = 'long-paths'; Files = "src\common\fs\fs.cpp src\common\fs\file.cpp $modsPaths"; Link = $modsCommon },
        @{ Name = 'sd-overlay'; Files = "$modsVfs\sd_overlay.cpp.obj $modsVfs\vfs\vfs.cpp.obj $modsVfs\vfs\vfs_real.cpp.obj"; Link = "$BuildDir\src\common\common.lib $BuildDir\_deps\fmt-build\fmt.lib WindowsApp.lib ntdll.lib" }
    )
    foreach ($modsTest in $modsTests) {
        $modsName = $modsTest.Name
        New-Item -ItemType Directory -Force "$modsOut\$modsName" | Out-Null
        $modsCommands = @('@echo off',
            'set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"',
            ('call "' + $modsVs + '\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul'), 'if not "%errorlevel%"=="0" exit /b 1',
            # One line of includes per test is past cmd's limit with Boost's: a response file.
            "cl @$modsOut\$modsName\args.rsp", 'if not "%errorlevel%"=="0" exit /b 1',
            "$modsOut\$modsName.exe", 'if not "%errorlevel%"=="0" exit /b 1')
        $modsArgs = '/nologo /O2 /MD /std:c++20 /EHsc /utf-8 /W3 /DNOMINMAX /DLIBARCHIVE_STATIC /I src /I tools/xbox/tests /I "' +
            $modsArchive + '" /I "' + $modsJson + '/include" /I "' + $modsFmt + '/include" ' + $modsBoostIncludes +
            " tools\xbox\tests\$modsName.cpp $($modsTest.Files) /Fo$modsOut\$modsName\ /Fe$modsOut\$modsName.exe /link /OPT:REF $($modsTest.Link)"
        Set-Content "$modsOut\$modsName\args.rsp" ($modsArgs -replace '\\" ', '" ') -Encoding ascii
        Set-Content "$modsOut\$modsName\run.cmd" $modsCommands -Encoding ascii
        & "$env:SystemRoot\System32\cmd.exe" /d /c "$modsOut\$modsName\run.cmd"
        if ($LASTEXITCODE -ne 0) { throw "Gate failed: $modsName" }
        Write-Host "ok: $modsName"
    }
    Write-Host 'PASS: mod framework gates'
} finally { Pop-Location }

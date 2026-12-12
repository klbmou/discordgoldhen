@echo off
setlocal EnableExtensions EnableDelayedExpansion

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "SRC=%ROOT%\src"
set "BUILD=%ROOT%\build"
set "STAGE=%BUILD%\pkg_stage"
set "OBJ2=%BUILD%\pkg_obj"
set "DOTNET=C:\Program Files (x86)\dotnet\dotnet.exe"

set "TITLE=Discord Lite"
set "TITLE_ID=DISC08090"
set "CONTENT_ID=IV0000-DISC08090_00-DISCORDLITE00000"
set "VERSION=01.00"

if "%OO_PS4_TOOLCHAIN%"=="" if exist "C:\OpenOrbis\bin\windows\create-fself.exe" set "OO_PS4_TOOLCHAIN=C:\OpenOrbis"
if "%OO_PS4_TOOLCHAIN%"=="" goto :no_toolchain
if not exist "%DOTNET%" goto :no_dotnet

set "DOTNET_ROOT=C:\Program Files (x86)\dotnet"
set "DOTNET_ROLL_FORWARD=LatestMajor"
set "PKGTOOL=%OO_PS4_TOOLCHAIN%\bin\windows\PkgTool.Core.dll"

echo [pkg 0/6] Building background plugin prx...
call "%ROOT%\build.bat" || exit /b 1

echo [pkg 1/6] Building launcher eboot...
if exist "%OBJ2%" rmdir /s /q "%OBJ2%"
mkdir "%OBJ2%" || exit /b 1
if exist "%STAGE%" rmdir /s /q "%STAGE%"
mkdir "%STAGE%\sce_sys" || exit /b 1
mkdir "%STAGE%\sce_module" || exit /b 1
clang --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -std=c11 -O2 -Wall -D__BSD_VISIBLE=1 -D_BSD_SOURCE=1 -isysroot "%OO_PS4_TOOLCHAIN%" -isystem "%OO_PS4_TOOLCHAIN%\include" -c "%SRC%\pkg_app\main.c" -o "%OBJ2%\main.o" || exit /b 1
ld.lld -m elf_x86_64 -pie --script "%OO_PS4_TOOLCHAIN%\link.x" --eh-frame-hdr -L"%OO_PS4_TOOLCHAIN%\lib" "%OO_PS4_TOOLCHAIN%\lib\crt1.o" "%OBJ2%\main.o" -lc -lkernel -lSceSysmodule -lSceSystemService -o "%OBJ2%\discord_lite_app.elf" || exit /b 1
pushd "%STAGE%"
"%OO_PS4_TOOLCHAIN%\bin\windows\create-fself.exe" -in "%OBJ2%\discord_lite_app.elf" --out "%OBJ2%\discord_lite_app.oelf" --eboot "eboot.bin" --paid 0x3800000000000011 || (popd & exit /b 1)
popd

echo [pkg 2/6] Staging payload and modules...
copy /y "%BUILD%\discord_lite.prx" "%STAGE%\discord_lite.prx" >nul || exit /b 1
copy /y "%OO_PS4_TOOLCHAIN%\samples\hello_world\sce_module\libc.prx" "%STAGE%\sce_module\" >nul || exit /b 1
copy /y "%OO_PS4_TOOLCHAIN%\samples\hello_world\sce_module\libSceFios2.prx" "%STAGE%\sce_module\" >nul || exit /b 1

echo [pkg 3/6] Generating home screen assets...
python "%ROOT%\tools\gen_assets.py" "%STAGE%\sce_sys" || exit /b 1

echo [pkg 4/6] Writing param.sfo...
"%DOTNET%" "%PKGTOOL%" sfo_new "%STAGE%\sce_sys\param.sfo" || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" APP_TYPE --type Integer --maxsize 4 --value 1 || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" APP_VER --type Utf8 --maxsize 8 --value "%VERSION%" || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" ATTRIBUTE --type Integer --maxsize 4 --value 0 || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" CATEGORY --type Utf8 --maxsize 4 --value "gd" || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" CONTENT_ID --type Utf8 --maxsize 48 --value "%CONTENT_ID%" || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0 || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" SYSTEM_VER --type Integer --maxsize 4 --value 0 || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" TITLE --type Utf8 --maxsize 128 --value "%TITLE%" || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" TITLE_ID --type Utf8 --maxsize 12 --value "%TITLE_ID%" || exit /b 1
"%DOTNET%" "%PKGTOOL%" sfo_setentry "%STAGE%\sce_sys\param.sfo" VERSION --type Utf8 --maxsize 8 --value "%VERSION%" || exit /b 1

echo [pkg 5/6] Creating gp4 and pkg...
pushd "%STAGE%"
"%OO_PS4_TOOLCHAIN%\bin\windows\create-gp4.exe" -out pkg.gp4 --content-id=%CONTENT_ID% --files "eboot.bin discord_lite.prx sce_module/libc.prx sce_module/libSceFios2.prx sce_sys/param.sfo sce_sys/icon0.png sce_sys/pic1.png" || (popd & exit /b 1)
"%DOTNET%" "%PKGTOOL%" pkg_build pkg.gp4 "%BUILD%" || (popd & exit /b 1)
popd
if not exist "%BUILD%\%CONTENT_ID%.pkg" goto :fail
if exist "%BUILD%\Discord_Lite.pkg" del "%BUILD%\Discord_Lite.pkg"
move /y "%BUILD%\%CONTENT_ID%.pkg" "%BUILD%\Discord_Lite.pkg" >nul || goto :fail

echo [pkg 6/6] Verifying pkg header...
powershell -NoProfile -Command "$b=[IO.File]::ReadAllBytes('%BUILD%\Discord_Lite.pkg')[0..3]; if ($b[0] -ne 0x7F -or $b[1] -ne 0x43 -or $b[2] -ne 0x4E -or $b[3] -ne 0x54) { exit 1 }"
if errorlevel 1 goto :fail_header

for %%F in ("%BUILD%\Discord_Lite.pkg") do echo OK: %%~fF  ^(%%~zF bytes^)
echo BUILD SUCCESSFUL
exit /b 0

:no_toolchain
echo ERROR: OO_PS4_TOOLCHAIN is not set and C:\OpenOrbis was not found.
exit /b 1
:no_dotnet
echo ERROR: dotnet runtime not found at "%DOTNET%".
exit /b 1
:fail_header
echo BUILD FAILED: pkg header is not 7F 43 4E 54.
exit /b 1
:fail
echo BUILD FAILED
exit /b 1

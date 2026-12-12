@echo off
setlocal EnableExtensions

rem ---------------------------------------------------------------------------
rem  discord_lite - build a GoldHEN background plugin (.prx) on Windows
rem  Requires: clang + ld.lld on PATH, OpenOrbis toolchain (OO_PS4_TOOLCHAIN)
rem  and deps\GoldHEN_Plugins_SDK. No Linux/WSL needed.
rem ---------------------------------------------------------------------------

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "SRC=%ROOT%\src"
set "BUILD=%ROOT%\build"
set "OBJ=%BUILD%\obj"
set "SDK=%ROOT%\deps\GoldHEN_Plugins_SDK"

if "%OO_PS4_TOOLCHAIN%"=="" if exist "C:\OpenOrbis\bin\windows\create-fself.exe" set "OO_PS4_TOOLCHAIN=C:\OpenOrbis"
if "%OO_PS4_TOOLCHAIN%"=="" goto :no_toolchain
if not exist "%OO_PS4_TOOLCHAIN%\link.x" goto :bad_toolchain
if not exist "%SDK%\crt\crtprx.c" goto :no_sdk
if not exist "%SRC%\main.c" goto :no_source

where clang >nul 2>nul || goto :no_clang
where ld.lld >nul 2>nul || goto :no_ld

if exist "%OBJ%" rmdir /s /q "%OBJ%"
mkdir "%OBJ%" || goto :fail

set "COMMON=--target=x86_64-pc-freebsd12-elf -DORBIS=1 -D__ORBIS__=1 -DPS4=1 -DOO=1 -D__PS4__=1 -DOOPS4=1 -D__OOPS4__=1 -D__BSD_VISIBLE=1 -D_BSD_SOURCE=1 -march=btver2 -mtune=btver2 -fPIC -funwind-tables -std=c11 -O2 -Wall -isysroot "%OO_PS4_TOOLCHAIN%" -isystem "%OO_PS4_TOOLCHAIN%\include" -I"%SDK%\include""

echo [1/4] Compiling plugin and SDK sources...
clang %COMMON% -c "%SRC%\main.c" -o "%OBJ%\main.o" || goto :fail
clang %COMMON% -c "%SDK%\source\GoldHEN.c" -o "%OBJ%\GoldHEN.o" || goto :fail
clang %COMMON% -c "%SDK%\source\Syscall.c" -o "%OBJ%\Syscall.o" || goto :fail
clang -target x86_64-pc-linux-gnu -ffreestanding -nostdlib -fno-builtin -fPIC -isysroot "%OO_PS4_TOOLCHAIN%" -isystem "%OO_PS4_TOOLCHAIN%\include" -c "%SDK%\crt\crtprx.c" -o "%OBJ%\crtprx.o" || goto :fail

echo [2/4] Linking plugin ELF...
ld.lld -m elf_x86_64 -pie --script "%OO_PS4_TOOLCHAIN%\link.x" -e _init --eh-frame-hdr -L"%OO_PS4_TOOLCHAIN%\lib" "%OBJ%\crtprx.o" "%OBJ%\main.o" "%OBJ%\GoldHEN.o" "%OBJ%\Syscall.o" -lSceLibcInternal -lkernel -lSceSysmodule -o "%BUILD%\discord_lite.elf" || goto :fail

echo [3/4] Creating fSELF prx...
pushd "%BUILD%"
"%OO_PS4_TOOLCHAIN%\bin\windows\create-fself.exe" -in discord_lite.elf --out discord_lite.oelf --lib discord_lite.prx --paid 0x3800000000000011 || (popd & goto :fail)
popd

echo [4/4] Verifying output...
if not exist "%BUILD%\discord_lite.prx" goto :fail_verify
for %%F in ("%BUILD%\discord_lite.prx") do echo OK: %%~fF  ^(%%~zF bytes^)
echo BUILD SUCCESSFUL
exit /b 0

:no_toolchain
echo ERROR: OO_PS4_TOOLCHAIN is not set and C:\OpenOrbis was not found.
exit /b 1
:bad_toolchain
echo ERROR: "%OO_PS4_TOOLCHAIN%" does not look like an OpenOrbis toolchain ^(link.x missing^).
exit /b 1
:no_sdk
echo ERROR: GoldHEN Plugins SDK not found at "%SDK%".
exit /b 1
:no_source
echo ERROR: "%SRC%\main.c" not found.
exit /b 1
:no_clang
echo ERROR: clang not found on PATH.
exit /b 1
:no_ld
echo ERROR: ld.lld not found on PATH.
exit /b 1
:fail
echo BUILD FAILED
exit /b 1
:fail_verify
echo BUILD FAILED: build\discord_lite.prx was not produced.
exit /b 1

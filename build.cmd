@echo off
rem Windows wrapper for build.sh: runs the same build inside WSL.
rem Usage: build.cmd          build kernel.elf
rem        build.cmd run      build, then boot it in QEMU
rem        build.cmd iso      build, then package a GRUB-bootable minic-os.iso
rem        build.cmd disk     (re)build disk.img + fat32.img + ext2.img
rem Needs WSL with gcc/as/ld/objcopy (and grub-mkrescue/xorriso/mtools for iso).

where wsl.exe >nul 2>nul
if errorlevel 1 (
    echo build.cmd: WSL is not installed - see "wsl --install". 1>&2
    exit /b 1
)
wsl.exe --cd "%~dp0." -e bash -lc "MAKEFLAGS=-j$(nproc) ./build.sh %*"
exit /b %errorlevel%

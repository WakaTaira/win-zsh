# win-zsh

[日本語](README.md)

win-zsh is a native Windows port of [zsh](https://www.zsh.org/) 5.9.3. It runs directly on the Win32 and NT APIs, with no `cygwin1.dll`, `msys-2.0.dll` or WSL, and works in ConPTY terminals such as Windows Terminal.

This page covers the essentials. The [Japanese README](README.md), [DESIGN.md](DESIGN.md) and [docs/recipes.md](docs/recipes.md) go into more detail and are written in Japanese.

## Features

- **The real zsh**: `fork()` is implemented by cloning the process with `RtlCloneUserProcess`, so subshells, `$(...)`, `<(...)` and pipelines that contain shell functions run through zsh's own C code. Changes to the zsh source are kept as a small patch series in `patches/`.
- **Job control and signals**: `&`, `fg`, `bg`, `jobs`, `kill`, `trap`, `Ctrl-C` and `Ctrl-Z` work.
- **Interactive use**: line editing (including emoji), `compinit` completion and `zsh/zpty` work. oh-my-zsh, zsh-autosuggestions, zsh-syntax-highlighting, zsh-async and pure have been tested.
- **Modules**: `zsh/pcre`, `zsh/net/tcp`, `zsh/net/socket`, `zsh/zftp`, `zsh/system` and others are built in.
- **Windows paths and scripts**: `C:/...`, `/c/...`, `C:\...` and `//server/share` are all accepted. `.exe`, `.cmd`, `.bat`, `.ps1` and shebang scripts can be run by name.
- **Extras**: `/dev/clipboard`, `zfswatch` (file watching), `mkfifo`, `setsid`, `tee`, `timeout` and `flock` are built in.

## Requirements

- 64-bit (x86_64) Windows 10 or 11. It is developed on Windows 11 and tested automatically on Windows Server 2025 and 2022. The full test suite also passes on Windows 10 22H2 in a virtual machine, except for `--headless`, which needs Windows 11 24H2.
- **Windows on ARM64 is not supported.** Use zsh in WSL there. v5.9.3-windows.3 and earlier still start on ARM64, but subshells and `$(...)` silently return nothing, so do not use them on ARM64.

## Install

Download the zip from [Releases](https://github.com/WakaTaira/win-zsh/releases), extract it anywhere, and run `bin\zsh.exe`. To use it in Windows Terminal, add a profile whose command line is that `zsh.exe`. The full path to `zsh.exe` must be shorter than 260 characters.

To build it yourself, you need MinGW-w64 GCC, CMake 3.20+, Ninja, Python 3.10+, Git and PowerShell 7:

```powershell
git clone --config core.autocrlf=false https://github.com/zsh-users/zsh.git upstream/zsh
python scripts/sync_upstream.py apply
pwsh scripts/build.ps1
```

## Main limitations

- `kill -TERM` lets Go programs and Git Bash programs clean up before they exit. Most other programs are terminated immediately. `kill -INT` also works for Python, Node.js and PowerShell.
- FIFOs made with `mkfifo` can only be opened by zsh. Common commands that only read files, such as `cat` and `sort`, accept them as arguments. For anything else, write `cmd < p` or `cmd > p`.
- Programs from Git for Windows receive only file descriptors 0 to 2.
- Programs from Git for Windows cannot be suspended with `Ctrl-Z`. `Ctrl-C` works.
- `chmod +x` does not make a file executable, and `chmod` cannot remove read permission.
- File names containing `:`, `?`, `*` and similar characters are stored with substitute characters. zsh, Git Bash and WSL show the original name, but native Windows programs cannot open these files by that name.
- `zsh/curses` and `zsh/db/gdbm` are not included.

The Japanese README and chapter 5 of DESIGN.md list the rest.

## If your antivirus blocks it

win-zsh clones its own process to implement `fork()`, and starts a thread in other processes to implement `kill -INT` and similar signals. Malware uses the same techniques, and `zsh.exe` is not code-signed, so antivirus software or Smart App Control may block it.

1. Check that the SHA256 of the zip matches the value shown on the [Releases](https://github.com/WakaTaira/win-zsh/releases) page. If it does not, delete the file.

   ```powershell
   Get-FileHash .\win-zsh-5.9.3-windows.5-x64.zip -Algorithm SHA256
   ```

2. If it matches, please [open an issue](https://github.com/WakaTaira/win-zsh/issues) with the detection name and the name of your antivirus software. For Microsoft Defender, you can also report a false positive to [Microsoft](https://www.microsoft.com/en-us/wdsi/filesubmission).
3. If you add an exclusion, limit it to `zsh.exe` itself. Excluding a whole folder or drive also stops scanning of any other file placed there.

## License

The code in this repository is under the [MIT License](LICENSE). Parts derived from zsh (`patches/`, the built `zsh.exe` and the bundled functions) are under the [zsh license](https://github.com/zsh-users/zsh/blob/master/LICENCE), and the embedded PCRE2 is under its [BSD license](https://github.com/PCRE2Project/pcre2/blob/main/LICENCE.md).

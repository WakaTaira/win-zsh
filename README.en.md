# win-zsh

[日本語](README.md)

win-zsh is a native Windows port of [zsh](https://www.zsh.org/) 5.9.3. It runs directly on the Win32 and NT APIs, with no `cygwin1.dll`, `msys-2.0.dll` or WSL, and works in ConPTY terminals such as Windows Terminal.

This page covers the essentials. The [Japanese README](README.md), [DESIGN.md](DESIGN.md) and [docs/recipes.md](docs/recipes.md) go into more detail and are written in Japanese.

## Features

- **The real zsh**: `fork()` is implemented by cloning the process with `RtlCloneUserProcess`, so subshells, `$(...)`, `<(...)` and pipelines that contain shell functions run through zsh's own C code. Changes to the zsh source are kept as a small patch series in `patches/`.
- **Job control and signals**: `&`, `fg`, `bg`, `jobs`, `kill`, `trap`, `Ctrl-C`, `Ctrl-\` and `Ctrl-Z` work. See [Main limitations](#main-limitations) for the exceptions to `Ctrl-Z`.
- **Interactive use**: line editing (including emoji), `compinit` completion and `zsh/zpty` work. oh-my-zsh, zsh-autosuggestions, zsh-syntax-highlighting, zsh-async and pure have been tested.
- **Modules**: `zsh/pcre`, `zsh/net/tcp`, `zsh/net/socket`, `zsh/zftp`, `zsh/system` and others are built in.
- **Regular expressions**: `[[ string =~ pattern ]]` follows the same rules as on Linux (glibc). `\d`, `\D`, `\n`, `\r` and `\t` also work, and character ranges follow code point order.
- **Windows paths and scripts**: `C:/...`, `/c/...`, `C:\...` and `//server/share` are all accepted. `.exe`, `.cmd`, `.bat`, `.ps1` and shebang scripts can be run by name.
- **Extras**: `/dev/clipboard`, `zfswatch` (file watching), `mkfifo`, `setsid`, `tee`, `timeout` and `flock` are built in.

## Requirements

- 64-bit (x86_64) Windows 10 or 11. It is developed on Windows 11 and tested automatically on Windows Server 2025 and 2022. The full test suite also passes on Windows 10 22H2 in a virtual machine, except for `--headless`, which needs Windows 11 24H2.
- **Windows on ARM64 is not supported.** Use zsh in WSL there. v5.9.3-windows.3 and earlier still start on ARM64, but subshells and `$(...)` silently return nothing, so do not use them on ARM64.

## Install

Download the zip from [Releases](https://github.com/WakaTaira/win-zsh/releases), extract it anywhere, and run `bin\zsh.exe`. To use it in Windows Terminal, add a profile whose command line is that `zsh.exe`. The full path to `zsh.exe` must be shorter than 260 characters. If long paths are disabled in Windows (`LongPathsEnabled`), choose an even shorter location, because the bundled function files must fit within the limit too. To make duplicated tabs open in the same folder, add the snippet in [docs/recipes.md](docs/recipes.md#windows-terminal) to `~/.zshrc`.

On a PC with several users, extract it under your own home folder. By default, other users can modify folders created directly under `C:\`.

If you have none of `.zshenv`, `.zprofile`, `.zshrc` and `.zlogin`, a setup guide for history, completion and key bindings starts. Press `q` to leave it, or `0` to create an empty `.zshrc` so that it does not appear again. To run it later, enter `autoload -Uz zsh-newuser-install`, then `zsh-newuser-install -f`. It replaces only the part it saved before, and keeps the previous file as `.zshrc.zni`.

You do not need to change `PATH` just to start zsh. To run it by name (`zsh script.zsh`) or to use scripts that start with `#!/usr/bin/env zsh`, add the `bin` folder to `PATH`. For use inside zsh only, add this line to `~/.zshrc`, with the folder you extracted to:

```zsh
path=(C:/Tools/win-zsh/bin $path)
```

To use it from PowerShell or Task Scheduler as well, add the folder to your user `Path` in the Windows environment variable settings, then reopen the terminal.

### Getting `ls`, `grep` and other commands

zsh does not include commands such as `ls`, `cat`, `mkdir`, `grep` and `sed`. On Linux they come with the system, but Windows does not have them, so you get `command not found`. If you have Git for Windows, add these lines to `~/.zshrc`. Set the first line to where Git is installed (with scoop, use `gitbin=~/scoop/apps/git/current/usr/bin`, without quotes):

```zsh
gitbin='C:/Program Files/Git/usr/bin'
path+=($gitbin)
alias find=${(q)gitbin}/find sort=${(q)gitbin}/sort
```

- Windows has its own, different `find` and `sort`, and they are found first when the folder is at the end of `PATH`. The third line switches only the `find` and `sort` that you type. It has no effect inside scripts.
- `path=($gitbin $path)` puts the folder first, which also works inside scripts. It replaces other Windows commands with the same name too, such as `whoami`, `tar` and `ssh`.
- [uutils-coreutils](https://github.com/uutils/coreutils) also works, but does not include `grep`, `sed` or `find`.

### Help for built-in commands

Add these lines to `~/.zshrc`. Then `run-help cd`, or `Esc` `h` while you type a command, shows its description. `man` is not needed.

```zsh
unalias run-help
autoload -Uz run-help
```

### Showing a file with `< file`

`< file` with no command shows the file. It uses `less` in a terminal and `cat` elsewhere, or the Windows `more.com` if neither is installed. If `LESS` is not set, it runs `less -FR`, so a file that fits on one screen is shown without waiting for a key. Set `READNULLCMD` to use another command. If you define a function named `more`, that function is used. Functions named `less` or `cat` are used only if you name them, as in `READNULLCMD=cat`.

### Building from source

To build it yourself, you need MinGW-w64 GCC, CMake 3.20+, Ninja, Python 3.10+, Git and PowerShell 7:

```powershell
git clone --config core.autocrlf=false https://github.com/zsh-users/zsh.git upstream/zsh
python scripts/sync_upstream.py apply
pwsh scripts/build.ps1
```

The first build downloads PCRE2. To build without it (and without `zsh/pcre`), run `pwsh scripts/build.ps1 -DWINZSH_PCRE=OFF`. The setting is kept in `build/`; pass `-DWINZSH_PCRE=ON` to undo it.

If `git pull` changes anything in `patches/`, apply the patches again before you build. This discards any edits you made in `upstream/zsh`:

```powershell
python scripts/sync_upstream.py apply --force
pwsh scripts/build.ps1
```

## Main limitations

- `kill -TERM` lets Go programs and Git Bash programs clean up before they exit. Most other programs are terminated immediately. `kill -INT` also works for Python, Node.js and PowerShell.
- FIFOs made with `mkfifo` can only be opened by zsh. Common commands that only read files, such as `cat` and `sort`, accept them as arguments. For anything else, write `cmd < p` or `cmd > p`.
- Programs from Git for Windows receive only file descriptors 0 to 2.
- Programs from Git for Windows cannot be suspended with `Ctrl-Z`. `Ctrl-C` works.
- A program that is waiting for a line of input, such as Python's `input()` or `findstr`, does not stop on `Ctrl-Z`. It only shows `^Z`. `Ctrl-\` has no effect either. `Ctrl-C` ends it. On Windows, `Ctrl-Z` at the start of a line followed by `Enter` means end of input.
- If a native Windows program that runs in the background (`&`) reads from the terminal, it takes what you type at the prompt. Add `</dev/null`, as in `python x.py </dev/null &`. The same applies when that program runs a zsh script, for example from a git hook, npm or make.
- Batch files (`.cmd` and `.bat`) started from zsh are read as UTF-8. Text saved in another encoding, such as Shift_JIS, is garbled, and the batch file may then use the wrong files or folders. Save it as UTF-8. A code page changed with `chcp` stays until you leave zsh. If other programs then show garbled text, run `chcp.com 65001`.
- The arguments passed to a program can be about 32,000 characters in total, or about 8,000 for batch files and `cmd.exe`. In a folder with many files, `ls *` can fail with `arg list too long`. Run `autoload -Uz zargs`, then `zargs -- * -- ls` to split the call. For batch files, also limit the length: `zargs -s 5000 -- * -- ./a.cmd`. The limit is lower than 8,000 because `zargs` does not count the quotes added around names with spaces.
- Setting `LANG` or `LC_ALL` to a value such as `en_US.UTF-8` does not change the sort order, the names of days and months, or digit grouping. They stay the same as in `C.UTF-8`, so uppercase sorts before lowercase. Use `${(oi)...}` to sort without regard to case.
- With `<(...)`, a Git Bash program that reads only the first 3 bytes, such as `head -c 3 <(cmd)`, fails. Write `cmd | head -c 3`. A Git Bash script that runs `source` on a `<(...)` argument sees an empty file. Use `=(...)` instead.
- If several processes use `read` on the same file or pipe at the same time, lines can be mixed, lost or repeated. Run `zmodload zsh/system`, then use `zsystem flock` so that only one reads at a time.
- `chmod +x` does not make a file executable, and `chmod` cannot remove read permission. Because there is no execute bit, a text file without `#!` still runs as a script when you type its name, except for document types such as `.txt` and `.csv`.
- Creating symbolic links needs Developer Mode or administrator rights. By default, `ln -s` from Git for Windows makes a copy instead. Run `zmodload -F zsh/files b:zf_ln`, then use `zf_ln -s`.
- `zfswatch` waits until writing to a file pauses, for up to 10 times the `-w` value. Changes to a file that stays open, such as a log, may not be reported until it is closed.
- File names containing `:`, `?`, `*` and similar characters are stored with substitute characters. zsh, Git Bash and WSL show the original name, but native Windows programs cannot open these files by that name.
- `zsh/curses` and `zsh/db/gdbm` are not included.

The Japanese README and chapter 5 of DESIGN.md list the rest.

## If your antivirus blocks it

win-zsh clones its own process to implement `fork()`, and starts a thread in other processes to implement `kill -INT` and similar signals. Malware uses the same techniques, and `zsh.exe` is not code-signed, so antivirus software or Smart App Control may block it. If a program started from zsh is blocked, zsh reports `permission denied`.

1. Check that the SHA256 of the zip matches the value shown on the [Releases](https://github.com/WakaTaira/win-zsh/releases) page. If it does not, delete the file.

   ```powershell
   Get-FileHash .\win-zsh-5.9.3-windows.5-x64.zip -Algorithm SHA256
   ```

2. If it matches, please [open an issue](https://github.com/WakaTaira/win-zsh/issues) with the detection name and the name of your antivirus software. For Microsoft Defender, you can also report a false positive to [Microsoft](https://www.microsoft.com/en-us/wdsi/filesubmission).
3. If you add an exclusion, limit it to `zsh.exe` itself. Excluding a whole folder or drive also stops scanning of any other file placed there.

## License

The code in this repository is under the [MIT License](LICENSE). Parts derived from zsh (`patches/`, the built `zsh.exe` and the bundled functions) are under the [zsh license](https://github.com/zsh-users/zsh/blob/master/LICENCE), and the embedded PCRE2 is under its [BSD license](https://github.com/PCRE2Project/pcre2/blob/main/LICENCE.md). The character tables are generated from Unicode data, which is under the [Unicode license](win32/src/LICENSE-unicode).

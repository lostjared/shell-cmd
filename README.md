# shell-cmd

Recursively find paths matching a pattern, then list them or execute a shell command for each match.

## Build

Requires a C++23 compiler and standard library with `<print>` and filesystem clock conversion support. The CMake build requires CMake 3.20 or newer.

```bash
mkdir -p build && cd build
cmake ..
make
```

Or install system-wide:

```bash
sudo make install
```

## Usage

```
shell-cmd [options] [--exec-cmd] [directory ...] "command %1 [%2 %3..]" pattern [extra_args..]
shell-cmd --files [options] [directory ...] [pattern]
shell-cmd --exec-argv [options] [directory ...] -- program pattern [args...]
```

Pass option values separately (`-d 1`, `--depth 1`) or attach them (`-d1`, `--depth=1`). Short flags can be grouped, as in `shell-cmd --files -a0 .`. Use an attached value for a pattern starting with a dash when passing it to an option such as `--exclude=-draft`.

Pass one or more existing directories before the command or pattern. The directories are searched in the order given. Sorting, slicing, and `--list-all` apply across the combined results. Use `--` after the directories if the command name or pattern itself names an existing directory. A leading `--` retains the single-directory syntax.

```bash
shell-cmd ./img ./Pictures "echo '%1'" '\.png$'
shell-cmd --files --sort ./img ./Pictures '\.png$'
```

Omit the directories to read paths from piped or redirected stdin, one per line. Each directory is searched recursively and each file is checked directly. An existing directory in the first positional argument takes precedence during automatic detection. Use `--stdin` to select newline-delimited stdin explicitly, or `--stdin0` for NUL-delimited paths. Omit the directories with either flag. When stdin supplies paths, `--confirm` reads replies from the controlling terminal.

```bash
echo "." | shell-cmd --files --smart-case '\.cpp$'
printf '%s\n' ./cmd.cpp ./argx.hpp | shell-cmd 'wc -l -- %1' '\.(cpp|hpp)$'
shell-cmd --files -0 . | shell-cmd --files --stdin0 --sort -0 '\.cpp$'
```

### Running a program with separate arguments

With `--exec-argv`, give the executable name, the search pattern, and then the arguments to pass to the executable. Use `--` before the executable name so arguments such as `-l` are passed through. Use `--expr` to replace the positional pattern.

```bash
shell-cmd --exec-argv --sort . -- wc '\.cpp$' -l -- '%1'
find . -type f -name '*.cpp' -print0 |
    shell-cmd --stdin0 --exec-argv --list-all -- wc '\.cpp$' -l -- '%0'
```

Each argument supports `%0`, `%1`, `%b`, `%e`, and `%c` substitution. Write `%%` for a literal percent sign before a placeholder character. With `--list-all`, a standalone `%0` expands to one argument per matched path. Each path stays a single argument even if it contains spaces, quotes, or newlines.

### Placeholders

| Placeholder | Description |
|-------------|-------------|
| `%0` | Filename only (no path) |
| `%1` | Full path to matched file |
| `%2+` | Extra arguments from command line |
| `%b` | Basename without extension (e.g., `report` from `report.txt`) |
| `%e` | File extension including dot (e.g., `.txt`) |
| `%c` | Zero-based index of the selected match in per-match mode |

`%c` starts at zero after filtering, sorting, and slicing. Write `%%c` to
pass a literal `%c`. For example, copy matching C++ files to `file0.cpp`,
`file1.cpp`, and so on in sorted order.

```bash
mkdir -p copydir
shell-cmd --sort --glob-exclude --exclude copydir . 'cp -- %1 ./copydir/file%c.cpp' '\.cpp$'
```

### Options

| Short | Long | Description |
|-------|------|-------------|
| `-z` | `--regex-match` | Use `regex_match` (entire path must match) instead of the default `regex_search` (substring match) |
| `-b` | `--glob` | Treat the search pattern as a glob (`*`, `?`, `[...]`) instead of regex |
| `-F` | `--fixed-strings` | Match the positional pattern as literal text |
| | `--ignore-case` | Ignore case in path and content patterns |
| | `--smart-case` | Ignore case in each pattern that contains no ASCII uppercase letters |
| | `--files` | Print matching paths without executing a command |
| | `--contains REGEX` | Keep files with at least one line matching the content regex |
| | `--exec-cmd` | Explicitly select command mode, which is also the default |
| | `--exec-argv` | Execute a program with separate arguments without a shell |
| | `--stdin` | Read newline-delimited paths from stdin |
| | `--stdin0` | Read NUL-delimited paths from stdin |
| | `--sort` | Sort matches by path and line number. With parallel jobs, commands start in sorted order and can finish in any order |
| | `--take N` | Use at most the first N matches |
| | `--range START,STOP` | Use matches from the zero-based index START up to but excluding STOP |
| | `--line-number` | With `--contains`, print each matching line as `path:line:text`. Implies `--files` |
| `-0` | `--null` | Terminate each output record with a NUL byte in `--files` mode |
| `-print0` | `--print0` | Print matching paths with NUL delimiters, equivalent to `--files -0` |
| `-i` | `--glob-exclude` | Treat the exclude pattern (`-x`) as a glob instead of regex |
| `-f EXPR` | `--expr EXPR` | Compose `glob()`, `regex()`, and `regex_match()` with `and`/`or`/`not` to replace the positional pattern |
| `-n` | `--dry-run` | Dry-run — print commands without executing |
| | `--output FILE` | Save expanded commands to a new Bash script |
| `-v` | `--verbose` | Print each expanded command to stdout before running it |
| `-a` | `--all` | Include hidden files and directories |
| `-l` | `--list-all` | If there are matches, run one command and expand unquoted `%0` to one argument per path |
| `-d N` | `--depth N` | Max recursion depth (0 = current directory only) |
| `-s SIZE` | `--size SIZE` | Filter by size: `+10M` (>10 MB), `-1K` (<1 KB), `4096` (exact). Suffixes: K, M, G |
| `-m DAYS` | `--mtime DAYS` | Filter by modification time: `+7` (older than 7 days), `-1` (within last day) |
| `-p MODE` | `--perm MODE` | Filter by permissions (octal), e.g. `755` |
| `-u USER` | `--user USER` | Filter by owner username |
| `-g GROUP` | `--group GROUP` | Filter by group name |
| `-t TYPE` | `--type TYPE` | Filter by type: `f` (file), `d` (directory), `l` (symlink) |
| `-x REGEX` | `--exclude REGEX` | Exclude files/directories matching REGEX (or a glob when combined with `-i`) |
| `-e` | `--stop-on-error` | Stop on first command failure |
| `-c` | `--confirm` | Show each expanded command and ask `[y/N]` before running it |
| `-j N` | `--jobs N` | Run N commands in parallel (default: 1) |
| `-w SHELL` | `--shell SHELL` | Shell to use for execution (default: `/bin/bash`) |
| `-h` | `--help` | Show help |
| | `--` | Treat all remaining arguments as positional |

---

## Save Commands to Run Later

```bash
shell-cmd --output commands.sh --sort --take 3 . 'wc -l %1' '\.cpp$'
bash commands.sh
```

`--output` writes the commands selected at export time to a new file. Bash
replays them from the original working directory with their placeholders
already expanded. Shell commands use the configured `--shell`, and
`--exec-argv` preserves each argument separately. The script uses the requested
job limit and stops launching commands when it observes a failure with
`--stop-on-error`. Parallel scheduling can differ from a direct run. Export takes precedence over
`--dry-run`, `--confirm`, and `--verbose`. Choose a path that does not exist.

## Listing Matching Paths

Use `--files` to see what matches or feed the paths to another program. The existing path, hidden-file, exclude, depth, and metadata filters apply. Omit the pattern to list every eligible file, or use `--expr` in its place. Use `--type d` to list matching directories.

```bash
# List visible files and skip the build directory
shell-cmd --files --glob-exclude --exclude build .

# Count lines in matching source files, including paths with spaces or newlines
shell-cmd -print0 --glob . '*.cpp' | xargs -0 -r wc -l --

# Pass matching paths to an MXParser program as separate arguments
shell-cmd -print0 . '\.c$' | ls-c -m cstd -r main.c --args0
```

`--files` writes one path per line by default and exits successfully when there are no matches. `-0` ends each record with a NUL byte, so paths containing newlines remain unambiguous. `--files` cannot be combined with `--list-all`. Execution options such as `--dry-run` and `--jobs` have no effect in this mode.

Pipe NUL-delimited output to a reader such as `ls-c --args0` or `xargs -0`.
Bash command substitution discards NUL bytes, and unquoted substitution
splits filenames at whitespace.

## Select a Slice of Matches

Run a command on the first three matches in traversal order, or list the second
through fourth matches in sorted order.

```bash
shell-cmd --take 3 . 'cat %1' '\.cpp$'
shell-cmd --files --sort --range 1,4 . '\.cpp$'
```

Selection happens after filtering and any requested sorting. With both options,
`--take` caps the number of results from `--range`. A stop index beyond the end
selects through the last match. `--take 0` and equal range bounds select nothing.
With `--line-number`, each matching line counts as one result. With
`--list-all`, the batch receives the selected paths and runs only if the
selection is nonempty.

## Search File Contents

`--contains REGEX` checks regular files after applying the path and metadata filters. It searches each line with an ECMAScript regex and applies `--ignore-case` or `--smart-case` if supplied. Use `^` and `$` to anchor the content regex to the start and end of a line. `--glob`, `--fixed-strings`, and `--regex-match` control path matching.

```bash
# List .cpp files containing TODO or FIXME
shell-cmd --files --contains 'TODO|FIXME' --glob . '*.cpp'

# Print the path, line number, and full text like grep -En
shell-cmd --contains 'TODO|FIXME' --line-number --glob . '*.cpp'

# Run a command once per matching file
shell-cmd --contains 'TODO|FIXME' --exec-cmd . "cat %1" '\.cpp$'
```

In the command example, `%1` is the matched file's path, so `cat` prints the entire file once even if several lines match. Use `--dry-run` to preview the commands. Choose one of `--exec-cmd`, `--files`, or `--line-number` for the invocation.

`--line-number` starts counting at 1 and prints each matching line once, even if the regex matches several times on that line. For example, `./src/main.cpp:42:// TODO: add validation`. Add `-0` for NUL-terminated records. With `-0`, the line text escapes NUL bytes as `\0` and backslashes as `\\`. In command mode, the program searches for the first matching line in each file. With `--list-all`, it runs the batch command only when at least one file matches. File open and read errors produce a diagnostic and a failing exit status.

## Pattern Matching Modes

Patterns apply to paths. Use a positional regex, glob, or literal pattern, or replace it with `--expr`.

### Default: Regex Search

By default, the pattern is an **ECMAScript regex** tested as a **substring search** against each file's full path. If the pattern appears anywhere in the path, the file matches.

```bash
# Matches any path containing ".cpp" — e.g. ./src/main.cpp, ./lib/foo.cpp
shell-cmd . "echo %1" "\.cpp"

# Anchor with $ to match only paths ending in .cpp
shell-cmd . "echo %1" "\.cpp$"

# Match .c, .cpp, .h, and .hpp files
shell-cmd . "echo %1" "\.(c|cpp|h|hpp)$"
```

Because this is a substring search, you do **not** need `.*` at the start of the pattern — `\.cpp$` is enough to match all paths ending in `.cpp`.

### `--regex-match` / `-z`: Full-Path Matching

With `-z`, the regex must match the **entire path** (equivalent to wrapping the pattern in `^...$`). This is useful when you want precise control:

```bash
# Only matches paths that are entirely ".*\.rs$" — same effect as default with anchors
shell-cmd -z . "echo %1" ".*\.rs$"

# Match files whose full path starts with ./src/ and ends with .cpp
shell-cmd -z . "echo %1" "\./src/.*\.cpp"
```

### `--glob` / `-b`: Glob Mode

With `-b`, write familiar shell wildcard patterns instead of regex. Glob metacharacters:

| Glob | Meaning | Regex equivalent |
|------|---------|-----------------|
| `*` | Match any number of characters, including newlines | `[\s\S]*` |
| `?` | Match exactly one character, including a newline | `[\s\S]` |
| `[abc]` | Match one of the listed characters | `[abc]` |
| `[!abc]` or `[^abc]` | Match any character not listed | `[^abc]` |

All other regex-special characters (`.`, `+`, `|`, `(`, `)`, etc.) are automatically escaped, so you never need backslashes.

The glob pattern is anchored — it must match the **entire** path (internally converted to `^...$`).

```bash
# Match all .cpp files
shell-cmd --glob . "echo %1" "*.cpp"

# Match all .c and .h files (character class)
shell-cmd --glob . "echo %1" "*.[ch]"

# Match .cpp and .hpp files
shell-cmd --glob . "echo %1" "*.[ch]pp"

# Match files starting with "test" and ending with .py
shell-cmd --glob . "echo %1" "*test*.py"
```

### Combining `--glob` with `--regex-match`

When both `-b` and `-z` are active, the glob is converted to regex and then full-path matching is applied. This is useful for matching the complete path with glob syntax:

```bash
shell-cmd --glob --regex-match . "echo %1" "*cmake*"
```

### Fixed Strings and Case Matching

`-F` / `--fixed-strings` searches the full path for literal text. It works with `--regex-match` to require a full-path match. Choose either fixed strings, `--glob`, or `--expr` for the search pattern.

Matching is case-sensitive by default. `--ignore-case` makes matching case-insensitive. `--smart-case` examines each pattern individually, including the content pattern, the exclude pattern, and each `--expr` predicate. A pattern containing an ASCII uppercase letter is case-sensitive. If both case options are supplied, the last one wins.

```bash
# Find paths containing [draft], including [DRAFT]
shell-cmd --files -F --smart-case . '[draft]'

# Pass a literal pattern starting with a dash
shell-cmd --files -F -- . '-draft'
```

---

## Exclude Patterns

The `-x` / `--exclude` option skips files and directories whose **filename** (not full path) matches the given pattern. By default, the exclude pattern is a **regex** (substring search):

```bash
# Exclude any file/directory whose name contains "build", "CMakeFiles", or "third_party"
shell-cmd -x "build|CMakeFiles|third_party" . "echo %1" "\.cpp$"

# Exclude .git and node_modules
shell-cmd -x "node_modules|\.git" . "wc -l %1" "\.ts$"
```

### `--glob-exclude` / `-i`: Glob Exclude

Add `-i` to treat the `-x` pattern as a **glob** instead of regex. The glob is converted to an anchored regex internally, so it must match the entire filename:

```bash
# Exclude files/dirs whose name matches the glob "build*"
shell-cmd --glob -x "build*" --glob-exclude . "echo %1" "*.cpp"

# Exclude object files
shell-cmd --glob -x "*.o" -i . "echo %1" "*.c"
```

### Mixing Regex Exclude with Glob Search

The `-x` pattern and the search pattern are **independent** — you can use `--glob` for the search pattern while keeping `-x` as a regex (the default), or vice versa:

```bash
# Glob search pattern, regex exclude pattern (no -i needed)
shell-cmd --glob -x "build|CMakeFiles|third_party" . "clang-format -i %1" "*.[ch]pp"

# Regex search pattern, glob exclude pattern (use -i)
shell-cmd -x "build*" -i . "echo %1" "\.cpp$"
```

---

## Expression Filter (`--expr`)

The `-f` / `--expr` option lets you compose complex match logic in a single argument, combining `glob()`, `regex()`, and `regex_match()` with boolean operators. When `--expr` is used, the third positional argument (regex) is **not required** — the expression replaces it.

### Grammar

Expressions are built from **functions**, **boolean operators**, and **parentheses**:

| Element | Description |
|---------|-------------|
| `glob("pattern")` | Convert the glob to an anchored regex and apply `regex_search` (same as `--glob`) |
| `regex("pattern")` | Substring regex search (same as default mode) |
| `regex_search("pattern")` | Alias for `regex()` |
| `regex_match("pattern")` | Full-path regex match (same as `--regex-match`) |
| `and` | Both sides must match |
| `or` | Either side must match |
| `not` | Negate the following expression |
| `( … )` | Group sub-expressions to control precedence |

Operator precedence (highest to lowest): `not`, `and`, `or`. Use parentheses to override.

### Examples

Match C++ files, exclude build directories:

```bash
shell-cmd . "echo %1" --expr '(glob("*.cpp") or glob("*.hpp")) and not regex("build|CMakeFiles")'
```

Single function — equivalent to a regex positional argument:

```bash
shell-cmd . "wc -l %1" --expr 'regex("\.py$")'
```

Nested boolean logic — Python or Rust sources, excluding tests and vendor:

```bash
shell-cmd . "echo %1" --expr '(glob("*.py") or glob("*.rs")) and not glob("*test*") and not regex("vendor")'
```

Full-path matching inside an expression:

```bash
shell-cmd . "echo %1" --expr 'regex_match("\\./src/.*\\.cpp")'
```

Combine `--expr` with other options (`-x`, `--size`, `--type`):

```bash
shell-cmd -x "node_modules" --size +1K --type f . "wc -l %1" --expr 'glob("*.ts") or glob("*.tsx")'
```

---

## Examples

### Basic Usage

Count lines in all `.cpp` files:

```bash
shell-cmd . "wc -l %1" "\.cpp$"
```

Dry-run to preview what would be executed:

```bash
shell-cmd -n . "clang-format -i %1" "\.(cpp|hpp)$"
```

Copy matched files to a destination, using filename-only placeholder:

```bash
shell-cmd . "cp %1 /tmp/backup/%0" "\.txt$"
```

### Depth and Hidden Files

Limit search to current directory (no recursion):

```bash
shell-cmd -d 0 . "cat %1" "\.md$"
```

Include hidden files:

```bash
shell-cmd -a ~ "echo %1" "\.bashrc"
```

### Extra Arguments

Use extra arguments — `%2` is replaced with the value passed after the regex:

```bash
shell-cmd . "cp %1 %2/%0" "\.log$" /tmp/logs
```

Multiple extra arguments:

```bash
shell-cmd . "cp %1 %2/%0 && echo 'copied to %3'" "\.conf$" /backup user@host
```

### Basename and Extension Placeholders

Convert WAV to MP3, using `%b` for the output filename without extension:

```bash
shell-cmd ~/music "ffmpeg -i %1 /tmp/mp3/%b.mp3" "\.wav$"
```

Organize files by extension:

```bash
shell-cmd -n . "mkdir -p /tmp/by-ext/%e && cp %1 /tmp/by-ext/%e/%0" ".*"
```

### List-All Mode

Run a single batch command with all matches:

```bash
shell-cmd -l . "wc -l -- %0" "\.cpp$"
```

Use `%0` unquoted in the command template. `shell-cmd` quotes each matched path so the command receives one argument per path, including names with spaces, quotes, or newlines.

### Metadata Filters

Find large files (over 10 MB):

```bash
shell-cmd . "ls -lh %1" ".*" --size +10M
```

Delete files older than 30 days, with dry-run:

```bash
shell-cmd --dry-run /tmp "rm %1" "\.tmp$" --mtime +30
```

Find executable files (permission 755):

```bash
shell-cmd . "echo %1" ".*" --perm 755 --type f
```

List files owned by root:

```bash
shell-cmd /etc "echo %1" "\.conf$" --user root
```

List only directories matching a pattern:

```bash
shell-cmd . "echo %1" "src" --type d
```

Combine filters — large `.log` files modified recently:

```bash
shell-cmd /var/log "wc -l %1" "\.log$" -s +1M -m -7
```

### Glob Mode Examples

Match all C/C++ source and header files:

```bash
shell-cmd --glob . "echo %1" "*.[ch]pp"
```

Format C/C++ files, excluding build directories:

```bash
shell-cmd --glob -x "build|CMakeFiles" . "clang-format -i %1" "*.[ch]pp"
```

Format C/C++ files, excluding with a glob exclude pattern:

```bash
shell-cmd --glob -x "build*" --glob-exclude . "clang-format -i %1" "*.[ch]pp"
```

Match files with single-character extensions:

```bash
shell-cmd --glob . "echo %1" "*.?"
```

### Parallel Execution

Run commands in parallel with 4 jobs:

```bash
shell-cmd -j 4 ./images "convert %1 -resize 800x600 /tmp/thumbs/%0" ".*\.jpg$"
```

### Safety Options

Confirm before each destructive command:

```bash
shell-cmd -c /tmp "rm %1" "\.bak$"
```

Stop on first error:

```bash
shell-cmd -e ./src "gcc -c %1 -o /tmp/%b.o" "\.c$"
```

---

## How It Works

The program recursively walks each specified directory using `std::filesystem`. For each entry:

1. Hidden files (names starting with `.`) are skipped unless `-a` is set.
2. The **exclude pattern** (`-x`) is tested against the entry's filename. If it matches, the entry (and its subtree, if a directory) is skipped.
3. The search pattern or expression is tested against the entry's full path, if supplied.
4. All active **metadata filters** (size, mtime, permissions, owner, group, type) are applied.
5. If `--contains` is supplied, each eligible regular file is searched for matching lines.
6. Listing mode prints paths or numbered matching lines. Command mode substitutes the placeholders and executes the command through the configured shell.

Glob patterns are converted to anchored regex before matching begins. With `--regex-match`, the search pattern must match the entire path and any exclude pattern must match the entire filename.

With `-l` / `--list-all`, `shell-cmd` collects the matched paths and runs one command with each path passed as a separate argument at unquoted `%0`. An empty list skips the command.

## shell-cmd vs `find -exec`

| Feature | `shell-cmd` | `find -exec` |
|---------|-------------|---------------|
| **Filename placeholder** | `%0` gives the filename without the path | No equivalent — requires `sh -c` + `basename` |
| **Full path placeholder** | `%1` | `{}` |
| **Extra arguments** | `%2`, `%3`, … with validation | Not supported — use shell variables |
| **Pattern matching** | ECMAScript regex (substring or full-path), glob mode (`-b`), or composable expressions (`--expr`) | Glob (`-name`) or implementation-varying `-regex` |
| **Exclude patterns** | Built-in `-x` with regex or glob (`-i`) | Requires negation logic or `! -name` |
| **Expression filters** | Built-in `--expr` — combine `glob()`, `regex()`, `regex_match()` with `and`/`or`/`not` | Boolean `-and`/`-or`/`-not` between find predicates |
| **Dry-run** | Built-in `-n` flag | No native support |
| **Verbose mode** | Built-in `-v` flag | No native support |
| **Filter by metadata** | Size (`-s`), time (`-m`), permissions (`-p`), owner (`-u`), group (`-g`), type (`-t`) | Size, time, permissions, ownership, type, boolean logic |
| **Parallel execution** | Built-in `-j N` | Requires `xargs -P` or GNU `parallel` |
| **Confirm mode** | Built-in `-c` flag | Requires `-ok` (not universally supported) |
| **Stop on error** | Built-in `-e` flag | No native support |
| **Summary stats** | Automatic (matched/run/failed counts) | No native support |
| **Portability** | Requires a C++23 build | POSIX-standard, available everywhere |

Side-by-side example — copy all `.txt` files to a backup directory, preserving filenames:

```bash
# shell-cmd
shell-cmd . "cp %1 /tmp/backup/%0" "\.txt$"

# find equivalent
find . -regex '.*\.txt$' -exec sh -c 'cp "$1" "/tmp/backup/$(basename "$1")"' _ {} \;
```

In short, `shell-cmd` offers a more ergonomic command-templating experience with built-in dry-run, parallel execution, confirm mode, stop-on-error, exclude patterns (regex or glob), composable expression filters (`--expr` with `and`/`or`/`not`), and summary statistics.

## Build the documentation site

Run `python3 build-docs.py` with Doxygen and Graphviz installed, then publish the
contents of `docs/html`. The build adds a content fingerprint to the JavaScript and
CSS filenames so browsers fetch fresh assets when they change.

## License

Released under the MIT License. See [LICENSE](LICENSE).

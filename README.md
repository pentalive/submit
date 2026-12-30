# Submit

A JCL-like batch subsystem for Linux.

You write a small **deck** file in a JCL-inspired language. `submit` compiles the
deck into an ordinary bash script, runs it, and delivers the results: compiler
messages, program output, source listings, a job log, and a banner page. They go
to the printer, to email, or both. Each job runs in its own temporary directory,
which is removed when the job ends.

```
$ submit interest.deck
```

Submit is a compiler, not an interpreter. It reads the whole deck first, reports
every mistake with a line number, and only then generates and runs anything. The
generated script is plain bash you can read (`submit -n deck`) and debug.

## Features

- Named steps (`//EXE`), each with its own file handles (`//DEF`), as in IBM JCL
- Temporary files and source code carried inside the deck (`//TMP`)
- Every step is timed and logged with its return code; the job stops at the first
  failure unless the step says `onerror=continue`
- Class A jobs run at once; class B jobs wait until the load average is low
- Run a job as another user (`user=`, root only)
- Deliver output to a printer or by email, per file or for the whole job
- Banner page at the front of the output, using `banner(6)` if installed
- Cleanup always happens, even when the job fails or is interrupted
- Configurable print command, for example `enscript` for landscape, two-sided output

## Requirements

- Linux with `bash`, `mktemp`, `awk` and a C compiler to build it
- `runuser` (util-linux), only if you use `user=` to switch users
- `lpr` or `lp` (CUPS client tools) for printing
- `mail`, `mailx` or `sendmail` for email delivery (needs a working local mail setup)
- Optional: `sysvbanner` for big-letter banner pages, `enscript` for formatted printing

## Build and install

```
cc -Wall -Wextra -O2 -o submit submit.c
sudo install -m 755 submit /usr/local/bin/submit
```

## A first deck

This compiles a C program and runs it, with the program writing to file handle 5.

```
//job interest user=youruser class=A disp=print
//rem Compile and run a small C program
//tmp interest.c
#include <stdio.h>

int main(void) {
    FILE *out = fdopen(5, "w");
    float value = 100.00, rate = .03;
    int i;

    if (!out) { perror("fd 5"); return 1; }
    fprintf(out, "Initial value %8.2f\n", value);
    for (i = 1; i <= 12; i++) {
        value += value * rate;
        fprintf(out, "period %02d value %8.2f\n", i, value);
    }
    return 0;
}
//*
//exe compile "cc -Wall interest.c -o interest"
//def handle=2 file=compile.msgs mode=write disp=print
//exe execute "./interest"
//def handle=5 file=interest.txt mode=write disp=print
//end
```

Run `submit -c interest.deck` to check it, `submit -n interest.deck` to see the
generated script, or `submit interest.deck` to run it.

## Deck reference

Every control line starts with `//` in column 1. Command names and parameter names
are not case sensitive. Parameters are `key=value`, in any order.

### `//JOB name [user=] [class=] [print=] [disp=] [banner=]`

Must be the first statement.

| Parameter | Meaning |
|---|---|
| `user=` | Run the job as this user. Root may name anyone; others only themselves. |
| `class=A\|B` | A runs at once. B waits until the load average is below `load_limit`. Default A. |
| `print=` | Print queue for this job. Default comes from `default_printer`. |
| `disp=print\|mail` | Where the job log, banner and `disp=print` files go. `email` is accepted for `mail`. Mail goes to the `user=` user, or to whoever ran `submit`. Default `print`. |
| `banner=yes\|no` | Put a banner page first. Default yes. |

### `//TMP name [scope=] [action=] [delim=]`

Creates a file from the lines that follow, up to a line that is exactly `//*`.

| Parameter | Meaning |
|---|---|
| `scope=job\|step` | `job` (default): exists for the whole job. `step`: exists only for the next `//EXE`. |
| `action=overwrite\|append` | What to do if the same name is declared twice. Default overwrite. |
| `delim=XX` | Use a different terminator line instead of `//*`. |

Everything inside a TMP body is data, including lines such as `//END` or `//* note`.
The body is written with a quoted here-document, so `$` and backticks are never
expanded. To keep a file after the job, copy it out with an ordinary step, for
example `//EXE SAVE "cp totals.txt /home/me/archive/"`.

### `//EXE stepname "command line" [onerror=stop|continue]`

Defines a step. The command runs in a bash subshell with the job directory as the
current directory, so a step's `exit` or `cd` cannot affect the next step. Step names
are unique and use letters, digits and `_`.

Unless a step redirects them, stdin is `/dev/null`, stdout goes to `STEPNAME.out` in
the job directory, and stderr follows stdout.

### `//DEF handle=N (file= | tempfile= | inline) [mode=] [disp=] [delim=]`

Attaches file handle N (0 to 99) to the step **above** the DEF. Each step starts
with no DEFs, and each step gets a fresh open of its files.

| Parameter | Meaning |
|---|---|
| `file=path` | A path. Relative paths are inside the job directory; `~/` is the job user's home. |
| `tempfile=name` | A file made by `//TMP`. |
| `inline` | The data lines follow the DEF, up to `//*`. Read-only. |
| `mode=read\|write\|append` | Default write (read for handle 0 and for inline). |
| `disp=` | A comma list of `print`, `mail` (or `email`), `keep`, `delete`. |

`disp=print` delivers the file to the job's destination: the printer, or the email
if the job says `disp=mail`. `disp=mail` always emails the file. `disp=delete` removes
a file outside the job directory at the end of the job, and is refused on a file
opened `mode=read`. Everything emailed goes out in one message: banner, files, log.

### `//REM text`

A comment.

### `//END`

Must be the last statement. A deck without it is rejected, which protects against
running a truncated deck.

## Using file handles from your programs

Descriptors are inherited, so the program just uses them.

**C:** wrap a descriptor once with `fdopen(5, "w")`, or use `write(5, ...)` directly.

**Fortran (gfortran):** Fortran uses unit numbers, not descriptors. Units 5, 6 and 0
are stdin, stdout and stderr, which are descriptors 0, 1 and 2. For normal prints use:

```
//def handle=1 file=results.txt mode=write disp=print
```

For any other descriptor, open it by name and use `position='append'` so an existing
file is not overwritten:

```fortran
open(unit=7, file='/dev/fd/9', status='old', action='write', position='append')
```

with `//def handle=9 file=extra.txt mode=append` on the step.

## Command line

```
submit [-n] [-c] [-o script] deckfile
```

| Option | Meaning |
|---|---|
| `-n` | Print the generated bash script instead of running it. |
| `-c` | Check the deck only. |
| `-o file` | Write the generated script to a file, do not run it. |
| `-V` | Print the version. |

Exit status is the job's return code, 2 if the deck has errors, and 1 for usage or
system errors.

## Configuration

`/etc/submit.rc` is read first, then `~/.submitrc`. Lines are `key=value`; `#` starts a comment.

| Key | Default | Meaning |
|---|---|---|
| `default_printer` | none | Print queue when the job has no `print=`. |
| `load_limit` | `4.0` | Class B jobs wait until the load average is below this. |
| `load_poll` | `30` | Seconds between class B load checks. |
| `tmpdir` | `/tmp` | Where job directories are created. |
| `umask` | `077` | Umask for the job. |
| `print_command` | `lpr` / `lp` | How a file is printed. `%f` is the file, `%q` the queue. |

For example, landscape and two-sided output through `enscript`:

```
print_command=enscript -q -r -j -p - %f | lpr -P %q -o sides=two-sided-short-edge
```

Check which duplex edge setting suits your printer with a test page.

## Compile once, run nightly

A common pattern is to build a program once and install it, then run it from a short
deck on a schedule.

```
//job nightly user=youruser class=B disp=mail banner=no
//exe run "drop"
//def handle=0 file=/home/youruser/data/today.txt mode=read
//def handle=1 file=report.txt mode=write disp=mail
//end
```

Submit does no scheduling of its own. Use cron:

```
0 2 * * * /usr/local/bin/submit /home/youruser/decks/nightly.deck
```

## Status

Early version (0.1). It has been tested with compile-and-go decks for C and Fortran.
Switching users with `runuser`, the class B load wait, and email delivery depend on
how your machine is set up, and have had the least testing.

Planned for a later iteration:

- A DEF with no handle, only to deliver a file
- `submit -k` to keep the job directory for debugging
- `listing=` levels on `//EXE` for compiler listings
- `//SET` symbols (`&DATE`, `&JOBNAME`), `//IF`/`//ELSE`, `//FOR` loops over files,
  step blocks, and `//PROC`

## License

Not yet chosen.

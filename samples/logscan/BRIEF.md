# logscan

A command-line tool that summarizes a log file: the everyday program most
people write first in a new language. It shows reading a file that may be
too large to load whole, parsing lines, counting into maps, sorting, and
reporting errors to the user.

## Usage

```
logscan <file>
```

- With no argument or more than one, it writes `usage: logscan <file>`
  and a line feed to standard error and exits with status 2.
- When the file can't be opened or read, it writes `logscan: <file>: `,
  the error and a line feed to standard error, and exits with status 1.
  The error's text is whatever the I/O error prints.
- Otherwise it writes the report below to standard output and exits
  with status 0.

The file may be larger than memory. Read it a line at a time and keep only
the counts.

## Input

Lines end with a line feed, and one `\r` before it is removed. The last
line may lack the line feed. Lines are numbered from 1, counting every
line.

A line that is empty or only whitespace is *blank*. It is skipped and
not counted. Every other line is counted, and is either *valid* or
*malformed*. A valid line is

```
<timestamp> <level> <component>:[ <message>]
```

The fields are split at single spaces: the timestamp is up to the first
space, the level is up to the second, and the component token is up to
the third space or the end of the line. The message is everything after
the third space, unchanged, and is empty when there is no third space.

The checks are made in this order, and the first that fails gives the
reason for a malformed line:

1. The line must be valid UTF-8: `not UTF-8`.
2. It must have at least three fields, so at least two spaces:
   `too few fields`.
3. The timestamp must be RFC 3339, as `datetime.parse_rfc3339` from `pkg/datetime`
   accepts it: `bad timestamp`.
4. The level must be `ERROR`, `WARN`, `INFO` or `DEBUG`:
   `unknown level "<level>"`.
5. The component token must be one or more of `a`-`z`, `0`-`9`, `_`, `.`
   and `-`, followed by `:`: `bad component`. The component is the token
   without its `:`.

## Report

```
lines: <counted lines> (<malformed lines> malformed)
levels: ERROR <n>, WARN <n>, INFO <n>, DEBUG <n>
components:
  <component> <count>
span: <earliest> to <latest> (<hh>:<mm>:<ss>)
busiest minute: <minute> (<n> lines)
errors:
  <timestamp> <component>: <message>
malformed:
  line <number>: <reason>
```

- `components` lists every component of a valid line, by count with the
  largest first, and in byte order of the name among equal counts. The
  name is left-aligned in 10 columns, then a space and the count.
- `span` gives the earliest and latest timestamps of the valid lines,
  in the canonical UTC form selected by `datetime.Rfc3339Timestamp`, and the time between them
  in whole seconds as hours, minutes and seconds of two digits each.
  Lines need not be in time order.
- `busiest minute` is the UTC minute with the most valid lines, the
  earliest among equal counts, formatted in the same UTC profile at its start.
- `span` and `busiest minute` are left out when there is no valid line.
- `errors` lists the `ERROR` lines in file order: timestamp in that UTC
  profile, component and message.
- `malformed` lists every malformed line in file order.
- A section with nothing in it keeps its heading line.

## Expected output

`logscan sample.log` prints `expected.txt` exactly. The sample has blank
lines, a CRLF line, an invalid UTF-8 byte, an offset time zone, a
fraction of a second, an impossible date, an empty message and lines out
of time order.

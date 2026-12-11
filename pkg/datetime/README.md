# Datetime: initial source draft

This first-party package adds civil date/time values and strict text codecs to the
primitive clocks, durations, and timestamps in `std/time`. It is vanilla BunnyHopper: no
intrinsics, unsafe blocks, C shims, ambient timezone lookup, or compiler changes.

**Status: early validated foundation, not a complete datetime package.** The compiler
built from the rebased main branch accepts the package. Focused package contracts pass
at opt=debug and opt=3, both normally and with ASan/UBSan on Linux. This is not an
exhaustive correctness proof or cross-platform validation. Named zones, IANA database
loading, DST resolution, and non-Gregorian calendars are not implemented.

Run the package contracts from the repository root:

```sh
python3 tests/packages/datetime/run.py
python3 tests/packages/datetime/run.py --sanitize
```

## Values and zero initialization

`Date` represents a proleptic-Gregorian date in years 1..9999. Internally it stores days
since 1970-01-01. BunnyHopper permits zero-initialized arrays of structs whose fields have
zero values, even with private fields. Consequently the representation deliberately
makes zero a valid date rather than relying on private constructors alone.

`TimeOfDay` stores nanoseconds since midnight, with hours 0..23, minutes and seconds
0..59, and nanoseconds 0..999999999. It rejects leap seconds and 24:00. Its zero is
midnight. `LocalDateTime` combines a date and clock reading; it has no timezone, including
no implicit association with the machine's local zone. Its zero is the Unix epoch's
civil date/time.

`UtcOffset` is a known fixed displacement in seconds strictly between -24 and +24 hours.
Its zero is known UTC. It does not identify a geographic zone or supply changing rules.
`OffsetDateTime` combines civil fields and an offset; its zero is the epoch at +00:00.
Equality compares local fields and offset, not only the resulting instant.

All representation fields are private. Construct values with `Date.new`,
`TimeOfDay.new`, `LocalDateTime.new`, `UtcOffset.from_seconds`, and
`OffsetDateTime.new`. Invalid external values return `ValueError`, not normalization.

Conversion through `OffsetDateTime.timestamp()` checks std/time Timestamp's i64
nanosecond range. Dates outside approximately 1677–2262 can still be parsed and stored
as civil values. `OffsetDateTime.from_timestamp(stamp, offset)` projects through an
explicit fixed offset, including floor handling before the epoch. No conversion loads
a timezone database or reads a clock.

## Standard text profiles

The following operations are strict and consume all input:

| Operation | Accepted profile |
|---|---|
| `Date.parse_iso` | YYYY-MM-DD, years 0001..9999 |
| `TimeOfDay.parse_iso` | hh:mm:ss, optional dot and 1..9 fraction digits |
| `LocalDateTime.parse_iso` | Date, uppercase T, then TimeOfDay |
| `OffsetDateTime.parse_rfc3339` | Date, T/t, TimeOfDay, Z/z or +/-hh:mm |

These are explicitly limited profiles, not acceptance of every ISO 8601 form. There is
no whitespace trimming, date guessing, current-year default, or precision rounding.
Byte positions in `TextError` refer to the original input, starting at zero.

`OffsetDateTime.parse_rfc3339` rejects -00:00 because it means the local offset is
unknown, and this type promises a known offset. This is intentionally stricter than
this package's instant-only Timestamp profile. A later text-preserving type could represent unknown
offsets without weakening this invariant.

The `Format` implementations use canonical numeric forms and trim fractional zeros.
UtcOffset/OffsetDateTime display second-level offsets when necessary; those displays are
not always RFC 3339. `to_rfc3339` explicitly rejects second-level offsets instead of
rounding them. Its zero-offset spelling is +00:00. Formatting is not lexical input
preservation.

Date, TimeOfDay, LocalDateTime and OffsetDateTime implement Encode/Decode using these
stable string profiles. Custom display patterns do not change those wire formats.
Decode failures explicitly map package errors into the format's DecodeError while
retaining a descriptive byte position. Zoned values are not given a hidden global-data
Decode implementation.

## Primitive Timestamp text and wire profile

`std/time.Timestamp` is the primitive POSIX nanosecond count. It has no implicit
`Format`, `Encode` or `Decode`; calendars and wire policy are not clock capabilities.

- `datetime.to_rfc3339(stamp)` returns the canonical UTC string.
- `datetime.parse_rfc3339(text)` returns a `time.Timestamp ! ParseError`.
- `datetime.Rfc3339Timestamp.new(stamp)` selects this profile for formatting and
  encoding; `timestamp()` returns the primitive value. The wrapper is plain,
  `Eq`, `Ord`, `Hash` and `Clone`; its zero value is the epoch.
- Derived record fields that previously relied on Timestamp's implicit codec
  use `datetime.Rfc3339Timestamp` instead. JSON remains a string, never an
  implicitly substituted integer count. Invalid strings map to
  `DecodeError.Invalid` with the decoder's location and no detail, preserving
  the previous codec's behavior; non-string inputs remain `UnexpectedKind`.

Formatting is always UTC with `Z`; nonzero fractions have up to nine digits and
no trailing zeros. The full `i64` nanosecond range round-trips, including
`1677-09-21T00:12:43.145224192Z` and `2262-04-11T23:47:16.854775807Z`.

Parsing preserves the former std/time profile: four-digit Gregorian date,
`T`/`t`, `hh:mm:ss`, optional dot and 1..9 fraction digits, then `Z`/`z` or
`+hh:mm`/`-hh:mm`, with no trailing input. Dates must exist; hours and offset
hours are at most 23, minutes and offset minutes at most 59, and second 60 is
rejected. Source offsets and lexical spellings are discarded. In particular,
`-00:00` is accepted as UTC by this instant-only compatibility profile, unlike
`OffsetDateTime`, whose offset must be known.

Errors remain `ParseError.Empty` for empty input, `Invalid` with the original
zero-based byte position (the first byte of an invalid field, or input length
when truncated), and `Overflow` for valid instants outside the nanosecond range.
The helpers share this package's Gregorian algorithms. They never read the
clock, query a locale or load timezone data.

## Reusable custom local-datetime codec

`LocalDateTimeCodec.compile` owns its tokens and literals. The pattern input may be
released after compilation; the codec retains no slice into it. It supports:

- `[year]`: four decimal digits;
- `[month]`, `[day]`, `[hour]`, `[minute]`, `[second]`: two digits each;
- arbitrary UTF-8 literal text; `[[` is a literal opening bracket.

All six fields must occur exactly once. Their order is explicit in the pattern. Optional
fields, alternative formats, localized names, fractions and numeric-width modifiers are
not part of this first profile. This narrow subset keeps the draft concrete without
pretending the final pattern language is settled.

`parse` returns a LocalDateTime. `format` returns an owning string and rejects nonzero
subseconds rather than discard them. A zero-initialized codec is uncompiled: operations
reject it, so implicit zero initialization does not bypass the compile contract.

The bundled package can be imported from an application without copying its
sources. An application-local `pkg/datetime` module overrides the bundled one:

```c
import "pkg/datetime";
import "std/io";

pub fn main() void ! Error {
    let codec = datetime.LocalDateTimeCodec.compile(
        "[year]-[month]-[day] [hour]:[minute]:[second]"
    ) catch (e) fail Error.from[datetime.PatternError](e);
    let local = codec.parse("2026-11-14 15:30:00")
        catch (e) fail Error.from[datetime.TextError](e);
    let offset = datetime.UtcOffset.from_seconds(7200)
        catch (e) fail Error.from[datetime.ValueError](e);
    let value = datetime.OffsetDateTime.new(local, offset);
    let stamp = value.timestamp()
        catch (e) fail Error.from[datetime.ValueError](e);
    io.print("civil: {}, UTC: {}\n", local, stamp);
}
```

The README example was also built and run successfully at opt=3. The explicit +02:00 offset is not
a substitute for resolving Europe/Helsinki's rules.

## Named-zone work, deliberately not stubbed

The next layer needs an owned/retained immutable ZoneDatabase and TimeZone snapshot.
The default database must be compiled into the application: no runtime network,
system-zoneinfo, or sidecar-resource dependency. Selecting a zone is explicit. Zone
objects must remain valid after their loader is released. Updating data creates a new
snapshot rather than changing existing values. Report missing data; never substitute
UTC or consult the network while parsing.

A local mapping should expose a gap, a unique result, or an overlap with ordered
candidates, separately from provider/range errors. Strict resolution rejects gaps and
overlaps. Explicit policy operations can choose a candidate or shift by the actual
transition length. Offset-zone conflict checks are separate from ambiguity resolution.
This must support non-hour and non-seasonal changes, not just a DST boolean.

Implement a complete bounded TZif reader and future-rule tails before claiming IANA/DST
support. A hand-written zone table with a frozen last offset is not sufficient. The
zoned wire-format candidate is RFC 9557, not an invented bracket syntax. A contextual
zoned text codec should receive its database explicitly.

## Release boundary and remaining scope

This is an optional first-party package intended to release with the compiler, not a new
standard-library module. std/time remains a one-way dependency. Calendar variants,
locale data, period differences, named-zone calendar arithmetic, and recurrence
remain separate increments. Do not add a
"day" Duration constant to represent calendar-day arithmetic across transitions.

The accompanying design study is `docs/datetime-codec-design.md`; actionable package and
language questions are in `ASTRA-HANDOVER.md`. Validation is limited to the package contracts described above.

## Checked duration arithmetic

`LocalDateTime` and `OffsetDateTime` provide `add(duration)`, `sub(duration)`,
and `since(earlier)`. Each returns a result with `ValueError`; `since` means
self minus earlier and returns the existing `std/time.Duration`.

Local arithmetic treats every civil day as 86400 seconds. Gregorian leap years
are respected, but a local value has no zone: its difference is not necessarily
elapsed time between wall-clock readings across a daylight-saving transition.
Fixed-offset arithmetic measures POSIX elapsed time. Addition and subtraction
retain the original offset; differences account for both operands' offsets.

These methods use widened arithmetic directly, not conversion through Timestamp,
so operands may lie anywhere in civil years 1..9999. A resulting datetime outside
that range returns `ValueError.CivilRange`. A difference outside the signed i64
nanosecond Duration range returns `ValueError.DurationRange`. Negative durations
and the minimum representable Duration are supported without negation overflow.

Calendar periods are a separate operation from elapsed-duration arithmetic. Named-zone calendar
arithmetic remains unimplemented and will require explicit gap/overlap resolution.
The timescale remains POSIX: leap seconds are not counted and parsing rejects
second 60. These operations do not claim leap-second-accurate SI elapsed time.

## Calendar periods

`Period` contains signed `i32` fields `years`, `months`, and `days`, each defaulting
to zero. Components are not normalized and may have mixed signs. A period is not
an elapsed duration: there is no implicit conversion to `std/time.Duration`.

`Date`, `LocalDateTime`, and `OffsetDateTime` each provide
`add_period(period, policy)` and `sub_period(period, policy)`. The required
`InvalidDatePolicy` is `.Reject` or `.Clamp`; there is no default policy.
For example, with `date` equal to January 31, 2024:

```c
let next = date.add_period(datetime.Period{ months = 1 }, .Clamp);
// Success: February 29, 2024. With .Reject, returns ValueError.Range(.Day).
```

Both operations combine years and months into a single month displacement,
resolve the original day in the target month, and only then apply days.
Reject returns `ValueError.Range` with `field = .Day` for an invalid day;
clamp selects the last valid day of that month. Each stage must stay within
civil years 1..9999 or returns `ValueError.CivilRange`. A day component cannot
rescue an out-of-range month stage. Intermediate arithmetic is widened before
negation, including subtraction of minimum i32 components.

Clock fields, including nanoseconds, are preserved; fixed offsets are also
preserved. These operations do not consult timezone rules. Subtraction negates
the components but retains month-then-day order: it is not an inverse operation
in general. For example, January 31 plus one clamped month yields February 29;
subtracting one month then yields January 29, not January 31.

This also occurs without clamping: January 28, 2024 plus one month and three days
with `.Reject` yields March 2. Subtracting the same period first moves to February 2,
then back three days to January 30, not January 28. Subtraction deliberately retains
the same stage order rather than reversing it.

Computing a calendar period between two dates is not provided: that requires a
separate contract for units and decomposition. Named-zone arithmetic and
explicit gap/overlap resolution remain future work.

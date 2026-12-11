# How AI was used, and how it was kept honest

QFuse was written with AI coding agents under one author's direction. This
page describes the working rules, because they are the part worth copying.

## The rules

1. **Nothing counts until it has run on a QNX 8.0 guest.** A change is not done
   when it compiles or when it looks right. It is done when a native test on
   the target passes on both architectures.
2. **Every fix needs a test that fails on the build before it.** The failing
   run is kept: the files in `docs/proof/` with `before` in their names are
   the same tests against the previous library.
3. **A deadline or threshold is never loosened to get a pass.** If a timing
   check fails, either the code or the measurement method is wrong, and that
   is what gets fixed.
4. **A feature whose effect no test shows is removed.** A sync-on-close mount
   option was written on a prediction that the exFAT driver would lose files
   closed without `fsync` when killed. The test showed it does not. The option
   was deleted the same day.
5. **Limits are written down next to the claim**, not in a separate section
   nobody reads: emulator, medians, one author, no physical medium.

## Review by a second model, with rules of evidence

After the first complete version, a second AI model was asked to attack the
project as a panel of hostile reviewers: a QNX filesystem engineer, a libfuse
maintainer, a security reviewer, an upstream maintainer, a contest judge and a
first-time user. The prompts required each finding to be labelled as read from
the source (with the line quoted), inferred, or guessed, and to say whether
real libfuse on Linux behaves the same way.

No finding was acted on until it had been checked against the code and, where
it mattered, on the target or on Linux:

| Round | Real, fixed with a failing-before test | Same as Linux FUSE, documented | Wrong |
| --- | --- | --- | --- |
| 1 | 5 | 4 | 5 |
| 2 | 10 code findings and 6 tutorial snags | 0 | 6 |
| 3 | 10 code, package and test findings and 6 wording fixes | 1, plus 1 kept by design and documented | 2 |
| 4 | 12 code and package findings (9 with a failing-before test, 3 checked by reading), 2 tests that claimed more than they showed, and 7 wording fixes | 2 | 1, and 1 detail that did not reproduce |
| 5 | 1 code finding with a failing-before test (`openfd()` could use up the handles kept for root), and 8 documentation, tutorial and package fixes | 0 | 4, and 1 confirmed by reading but left unchanged (a log call made while a lock is held) |

Examples of each kind:

- **Real:** one `write` of 300,000 bytes returned 65,536; `chmod` passed the
  client's raw mode on as root; a counter added the previous day was never
  decreased. See [verification](verification.md).
- **Same as Linux:** removing an open file through a different-case name on
  exFAT aborts the driver. It was run on real Linux FUSE and aborts there too
  ([linux-case-variant.txt](../proof/linux-case-variant.txt)).
- **Real, from round four:** a mount stopped while one callback was stuck
  kept its name in the namespace with nobody receiving, so every new lookup
  hung; a test now shows `ENOENT` after 1 ms where v0.9.1 waited.
- **Wrong:** "internal mutexes lack priority inheritance" (it is the QNX 8.0
  default); "shorten the tick with `ClockPeriod()`" (QNX 8.0 does not allow
  it); "`direct_io` files of size 0 cannot be read" (they can, and a test
  shows it).

The reviewing model was wrong about a third of the time and right about things
the author's own agent had missed, including a defect that agent had
introduced the day before. Neither alone would have been enough; what made the
loop useful was that every claim had to survive the target.

## A tool that came out of it

`scripts/port-audit.py` does by reading what the porting guide asks you to do
by hand: it reports which FUSE API a filesystem uses, which callbacks QFuse
will and will not call, which libfuse functions and mount options it relies
on, and where its per-platform code is. What QFuse supports is read from this
repository's own sources, so the report follows the library. Run on the three
ported projects it points at the same places the ports had to change.

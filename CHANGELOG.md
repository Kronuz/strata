# Changelog

## Unreleased

- The index records the term of the log entry at its applied position: `apply(const transaction&,
  files::position at, std::uint64_t term = 0)` and `applied_term()`. At a new position, a lower
  term, or another term at the applied log index, throws `std::invalid_argument`. Install adopts
  the source generation's term; a standalone or logged index records 0 and refuses another
  (docs/mechanisms/applied-term.md).
- The manifest log carries an `applied_term` scalar after `applied_count`; the files version is
  0x8000'0009. A log of 0x8000'0008 opens with term 0 and rolls over to the new version at its
  first commit.

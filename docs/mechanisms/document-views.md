> Status: CURRENT (2026-12-24) on quest/xapiand/doc-views-strata; the design is Xapiand
> `docs/design/indexing-allocations.md` D4 (strata's contract, items 1, 3 and 4), L3 and L5.

# Document views: every byte is borrowed until apply returns

A transaction's documents and operations own no bytes. `core_part::key`, `stored_plugin::part::stored`,
`basic_operation::key`, `meta_key` and `meta_value` are `std::string_view`s, and a layout's parts may
hold spans. The caller keeps what they view alive until `index::apply` returns; strata copies what it
keeps past that point. A caller that builds bytes for the transaction can copy them into the
transaction's own `storage`, which lives as long as the transaction.

## view_storage

`view_storage` (core/reader.hh) is the one storage for views: blocks that never move, so a view or
span it returns stays valid until a `truncate()` or `clear()` below it. Both keep the blocks for the
next takes, and nothing is allocated before the first take. `copy(bytes)` copies bytes,
`take<T>(n)` returns a span of trivially copyable values. It serves three owners:

| Owner | Holds | Lives |
|---|---|---|
| `basic_transaction::storage` | a decode's arrays; bytes a builder copies for the transaction | the transaction; `clear()` keeps its blocks |
| `buffer::kept` (core/index.hh) | whole records' encoded documents and their decoded arrays | the write buffer, until its flush installs |
| a caller's own | whatever its documents view | the caller's choice |

## Where strata copies what it keeps

- **Inline records.** A record that fits a lane chunk copies the key and the stored bytes into the
  lane (write-buffer.md); nothing else of the document is kept.
- **Whole records.** A document the inline form cannot hold (a part the segment writer reads beyond
  the stored bytes, or a record past a chunk) is held whole. `keep_whole` (core/index_apply.hh)
  encodes it with `command::encode_document` into `buffer::kept` and decodes it back from those
  bytes with `command::decode_document`, its arrays taken from `buffer::kept` too. The record's
  `document` object lies in the lane, its views into `buffer::kept`, so the flush, the buffer's
  digest, live reads and the segment writer's borrowed stored records read it as before. The
  buffer charges `kept.taken()` as the bytes whole records hold beyond the lane. Because any layout
  can hold a document whole, every part needs the codec hooks:
  `encode_part(std::string&, const part&)` and `decode_part(files::detail::reader&, part&, view_storage&)`.
- **Inverting layouts.** The inverter takes each accepted document inside `apply` (`invert_pending`)
  and copies what it keeps; the record keeps the key alone.
- **The turn log.** A logged index encodes the transaction into its command before `apply` returns.
- **Meta.** `set_meta` copies its key and value into the index's meta map and undo log.

## Replay and decode

`command::decode(bytes, t)` clears `t` and fills it: every key, record and meta string is a view of
`bytes`, and the arrays a part's decode needs come from `t.storage`. The caller keeps `bytes` alive
for as long as it uses `t`. Replay (`replay_log`, core/index_turns.hh) decodes each command into one
transaction it reuses: a batch's commands view `r.payload`, which the replayed records outlive, and
a chunk run's views point into `whole`, its reassembled bytes, which live until that apply returns.

## The group's transaction

`strata::group` owns one transaction (`tx_`) and lends it to the application at each attempt at an
entry: it calls `tx_.clear()` and then `bool transaction(const state&, const entry&, transaction& out)`,
which fills `out` and answers false for an entry with no strata write. The views borrow the entry's
command bytes and the application's own storage, or `out.storage`; they live until the apply returns.
A retried entry (an owed flush, a stage-1 throw) calls the hook again, which fills the transaction
again from the same starting state. Within one run of the apply chore the operations vector and the
storage keep their capacity, so refilling allocates nothing after the run's first entry. When the
chore stops (its queue empty, a park, a stall, a hold, a close) it moves `tx_` out under the group's
lock and frees it outside: an idle or closed group holds no transaction bytes, since a host keeps
millions of groups open (the footprint test bounds an idle group's own heap at 1 KiB). A retry after
a park refills a fresh transaction to the same contents. `placement::root` keeps the command it
decoded in a member, which its operations view until the next entry's.

A moved-from `view_storage` is empty: its blocks go with the move and its marks reset, so a
moved-from transaction refills as a new one.

## Tests

- `write_buffer_test whole_records_keep_their_bytes` (test/whole_records.hh): documents whose bytes
  are overwritten and freed as `apply` returns, held whole by a non-inverting index
  (`flush_threads = 2`), read, digest and flush as an inverting index's do from the same
  transactions, their arrays included.
- `standalone_turn_log_test views`: a decode's views lie in its input; a logged index whose
  transactions' bytes are freed after apply replays after a reopen to the same digest, a chunk run
  and a whole record among them.
- `group_build_wait_test refill`: waves of 20 entries queue behind the held chore and apply in one
  run; every refill of the group's one transaction allocates nothing (`operator new` counted on the
  chore), most fills are refills, and every retried entry refills it to the same contents. Every
  other mode of the test checks the same of its fills.
- `group_footprint`: an idle and a closed group's own heap stays within its bound with `tx_`.

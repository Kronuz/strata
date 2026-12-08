> Status: built (quest strata-index-attributes). Contract `strata:placement-records`; code in
> `include/strata/placement/records.hh` and `root.hh`; tests `test/placement/root_records_test.cc`
> and `root_group_test.cc`. The root's other records and its keys: `placement-root.md`. Bytes are
> pre-release: open until the first release.

# The root's index record

Each index has one namespace record in the root, under `P` + its path (`/` stored as byte 0). It
says where the index lives and carries the application's bytes beside it.

| Field | Meaning | Changed by |
|---|---|---|
| `rf` | data replicas wanted per shard, at least 1 | `set_rf` (repair) |
| `settings_version` | the index settings' version | `create_namespace` |
| `shards` | per shard: group id (nonzero, distinct), incarnation (at least 1), members (node, role; the first a voter, the preferred leader) | `create_namespace`, repair (`replace_namespace`) |
| `attributes` | the application's opaque bytes: Xapiand stores a multi-shard index's schema there, so any node routes a write to its shard with no extra hop | `create_namespace` (optional, in the creating commit), then `replace_attributes` alone |

## Bytes

```
format 1:  1  rf  settings_version  shard-count  { group incarnation member-count { node role } }
format 2:  2  (the same fields)  attributes-length  attributes
```

Integers are LEB128 in their shortest form; a role is one byte. A record with attributes is
format 2 and its attributes are never empty; a record without them is format 1. Each record so has
one encoding (the fuzzer's round trip, `root_fuzz.cc`), every strict prefix of a format-2 record is
refused (its attributes are not optional there), and a record written before attributes existed,
format 1, reads as a record with empty attributes.

The decoder refuses, as `corrupt_record`, an unknown format, format 2 with empty attributes, a
length or count past the bytes left (checked before anything is allocated), and trailing bytes.
The attributes need no cap of their own: their length is bounded by the record's bytes, and the
record by strata's stored-record cap (`format::max_stored_record`, 64 MiB) when the root writes it.

## The conditional replace

`replace_attributes(view, path, read, attributes, current)` is the application's compare-and-set.
`read` is a `namespace_stamp`, `{group, version}`: the record's first shard's group id and its
strata version, as `view::namespace_at(path)->stamp()` returns them.

The version alone does not name a record: a path deleted and created again starts its record at
version 1 again, since a put on an absent key starts at 1. The first shard's group id names the
incarnation, because group ids are never reused (a command may not erase the `G` counter) and
repair changes a shard's members, never its group. So the stamp names one incarnation's one
version, and a cache of the attributes keys by `(path, stamp)`, never by version alone.

1. The leader prepares it from its view (the index plus its own commands placed and not applied).
   When the record's stamp there is not `read`, it is refused at prepare (`version_conflict`,
   `current_version` the record's version) and `current` hears the current stamp (`{0, 0}` when
   the path is absent). Nothing is placed.
2. Otherwise the command puts the record with only `attributes` changed, expecting the version
   read. Strata applies it only at that version, so a command prepared from a stale view is
   refused at apply with the version it found. The condition is the caller's, so that refusal is
   the caller's answer, not a re-prepare. Apply checks the version only. The group was checked at
   prepare, against a view that holds every command ordered before this one: the leader's applied
   state plus its own pending commands.

The stamp is the record's, not the attributes': any change to the record, a repair's included,
moves it, so a caller may have to retry after a repair that left the attributes as they were. The
caller's loop is: read, build, replace at the stamp read, and on `version_conflict` retry at the
stamp `current` names, or read again.

**Ceiling.** Every root command is refused `invalid` at prepare when its bytes pass
`strata::command::max_bytes` (64 MiB, consensus's command ceiling and strata's stored-record cap),
so an oversized attributes replace or create is never placed. Out-parameters (`placed`,
`assigned`) hear nothing from a refused command.

`create_namespace` takes the attributes as an optional last argument, so an index created with
its schema is one root commit and no reader sees the record without it; a create without them
stores format 1.

`replace_namespace` (repair's members, roles and incarnations) keeps the current attributes
whatever record it is given, so repair never overwrites what the application wrote.

`root_group_test`'s `attributes` case creates with and without attributes (format 2 at version 1;
format 1 byte for byte), runs two writers at one version (one applies, the other is
refused naming v + 1, its retry at v + 1 applies, shards, rf, settings version and loads
unchanged), two commands prepared from one view (the second refused at apply), and repair's
replace keeping the attributes. It also covers a repair prepared before a replace and applied
after it (it conflicts, is prepared again and keeps the attributes), a delete and re-create (a
replace at the old stamp is refused, naming the new stamp), and attributes past the ceiling
refused at prepare by both replace and create. The fuzz corpus holds a format-2 seed
(`root_corpus/namespace-attributes`).

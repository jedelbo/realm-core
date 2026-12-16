# Case-folded string index: work in progress

Branch: `je/folded-string-index` (from `master`). This file records the state of the work so it can be
continued on another machine. Delete it when the work is done.

## Goal

Case-insensitive equality (`==[c]`, `EqualIns`) is the most common string query, but the `StringIndex`
handled it badly. `IndexArray::index_string_all_ins` builds upper- and lower-case copies of the needle
and, at every 4-byte level of the tree, walks up to 16 upper/lower combinations of the key (`SearchList`,
`generate_key`). Every candidate is confirmed by calling `case_map` on the column value, which allocates.
There is also a known bug (FIXME in `SearchList`): a multi-byte character that spans a 4-byte key
boundary can be combined wrongly.

The fix: store strings **case folded** in the index. A case-insensitive lookup is then a single tree
walk on the folded needle. A case-sensitive lookup walks the same path and keeps only exact matches at
the leaves.

## Decisions taken

1. **One fold rule on every platform.** `fold_case()` in `src/realm/unicode.{hpp,cpp}` lowercases
   ASCII A-Z and Latin-1 U+00C0..U+00DE except U+00D7 (×). It works byte by byte and keeps the length.
   Applying it twice gives the same result. It never fails, even on invalid UTF-8: a byte 0x80..0x9E
   (except 0x97) is folded only if the byte before it is 0xC3. This is exactly what non-Windows
   `case_map(…, false)` did. Windows' `case_map` (`LCMapStringEx`, full Unicode) must be changed to the
   same rule (step 6), because index contents are stored in the file and files move between platforms.
   We accept losing full-Unicode `[c]` on Windows.
2. **The fold is part of the file format.** Changing its output requires another format bump and an
   index rebuild.
3. **Which indexes are folded:** `ClusterColumn::case_folded()` returns `!full_word()`. General indexes
   on String columns and on String values in Mixed columns are folded. Not folded: values of other types
   (their index data is raw binary), full-text indexes (the tokenizer already lowercases), and indexes
   over lists of strings (they rebuild the exact string from the keys and never read the column).
4. **File format 25.** Upgrading from an older format rebuilds those indexes
   (`Table::rebuild_case_folded_indexes()`, called from `Transaction::upgrade_file_format`). Side effect:
   a v24 file can no longer be opened read-only without an upgrade.
5. **Planned list order (step 3):** leaf lists ordered by (folded value, exact value, ObjKey). Exact
   matches stay a contiguous range, so case-sensitive lookups stay a binary search and can return the
   range without copying. A `[c]` lookup takes the whole folded range: no copy if every value in it is
   identical, otherwise merge the exact-value groups (usually 2–3) by ObjKey. The alternative we
   rejected was ordering by ObjKey within a folded group: `[c]` would never copy, but case-sensitive
   lookups would have to scan the whole list.

## Done

| Step | Commit | What |
|------|--------|------|
| 1 | `Add canonical case folding for the string index` | `fold_case`, `compare_folded`, `equal_folded` (no allocation), `FoldedString` (64-byte inline buffer, keeps null distinct from empty). Tests `Unicode_FoldCase_*` and `Unicode_FoldedString_Storage` in `test/test_index_string.cpp`. |
| 2 + 5 | `Store strings case folded in the string index` | `IndexKeyData` in `index_string.hpp` is the only way index bytes are produced (insert, set, erase, all lookups). Format bump 24 → 25 with index rebuild on upgrade. Tests `StringIndex_CaseFolded_*`. |

Steps 2 and 5 had to go in one commit: folding without the upgrade breaks `Upgrade_Database_23`, which
upgrades a stored v23 file that keeps its old, unfolded indexes.

Test status at the time of the step 2+5 commit (debug build, Linux):
- `realm-tests`: all 1675 tests pass.
- `realm-object-store-tests`: all 410 test cases pass.

## Remaining steps

3. **List order and comparator.** `SortedListComparator` (`index_string.cpp`, near the TODO that mentions
   "post version 23") compares with `Mixed::compare`. Change it to (folded, exact) using
   `compare_folded`, keep lists in that order on insert (`insert_to_existing_list*`, the list creation in
   `leaf_insert` that uses `value < v2`), and replace `find_start_of_unsorted`/`find_end_of_unsorted`
   with `lower_bound`/`upper_bound`. The format-25 rebuild guarantees lists are sorted. Today all
   entries in a list below `s_max_offset` already have equal folded bytes, so the folded order only
   matters for lists past `s_max_offset` (200-byte common prefix).
   `has_duplicate_values()` is already exact (it walks exact groups); recheck it after the change.
4. **Rewrite the `[c]` lookup.** Replace `index_string_all_ins`, `SearchList`, `generate_key`,
   `replicate_4_lsb_x8` and `from_list_all_ins` with a single walk on the folded needle
   (`IndexKeyData`). At a single entry compare with `equal_folded`. At a list take the folded range.
   Consider adding case-insensitive `count`/`find_first`.
5. Done (with step 2).
6. **Query engine.** `StringNode<EqualIns>::_search_index_init` (`query_engine.cpp`) can use a no-copy
   range when one is available. Make the scan path (`EqualIns`, `case_map`) agree with `fold_case` on
   every platform: drop the `LCMapStringEx` branch in `case_map`, then remove the `_WIN32` limit in the
   `Unicode_FoldCase_MatchesCaseMap` test.

Later, optional: an index-assisted `BEGINSWITH[c]` (the folded keys make prefix search possible, but
`_index_string_find_all_prefix` only works for full-word indexes today). Also benchmark before and after
with `QueryInsensitiveString`, `QueryInsensitiveEqual` and the primary-key lookup benchmarks in
`test/benchmark-common-tasks/main.cpp`. Primary-key lookups now fold the needle, so check they did not
get slower.

## Things learned the hard way

- `find_all_no_copy()` reports a match on the **last** entry of a list as `FindRes_single`
  (a shortcut in `from_list<index_FindAll_nocopy>`). Tests that look at the index structure must probe
  the first entry of a list.
- With folding, a list can hold different values with the same index bytes ("Hello" and "hello"). A debug
  assertion in `leaf_insert` assumed every entry of a list was equal; it now checks that every entry has
  the same `IndexKeyData`. Regression test: `StringIndex_CaseFolded_SplitVariantList`.
- `StringIndex_CaseFolded_SharedSlot` checks that folding really happens (it fails on `master`). The
  other `CaseFolded` tests check correctness and would also pass without folding.
- The local `clang-format` is newer than the one the repo was formatted with: it reformats untouched
  code (e.g. `StringIndex::dump_node_structure`). Revert such hunks before committing.
- The IDE's clangd shows false errors (missing include paths, stale headers); trust the ninja build.
- There is no v24 fixture file; the 24 → 25 rebuild is covered only through `Upgrade_Database_23`.

## Build and test

```sh
cd build-debug && ninja realm-tests realm-object-store-tests
cd test && UNITTEST_FILTER="StringIndex_* Unicode_* Upgrade_*" ./realm-tests   # ~seconds
./realm-tests                                                                   # full core, ~1m40s
cd object-store && ./realm-object-store-tests
```

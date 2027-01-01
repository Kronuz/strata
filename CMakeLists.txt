cmake_minimum_required(VERSION 3.18)
project(strata LANGUAGES C CXX)

include(FetchContent)

# Building blocks (Kronuz libraries). Point FETCHCONTENT_SOURCE_DIR_<NAME> at local
# checkouts to develop them together.
set(TASK_ASIO OFF CACHE BOOL "" FORCE)
# Each building block is pinned to the commit its Phase 1 gate numbers were measured at.
FetchContent_Declare(fst GIT_REPOSITORY https://github.com/Kronuz/fst.git GIT_TAG 7338f564f7c1c6c67e9f0cc8040d68e466592fb3)
FetchContent_Declare(task GIT_REPOSITORY https://github.com/Kronuz/task.git GIT_TAG 477a7d3f15a8951f2047616b834753177d838a8b)
FetchContent_Declare(hashes GIT_REPOSITORY https://github.com/Kronuz/hashes.git GIT_TAG e3bf5b6167775f26dd14f89f210f687b0253241b)
FetchContent_Declare(crc32c GIT_REPOSITORY https://github.com/Kronuz/crc32c.git GIT_TAG 0d5460d277170e92f33ffc148746f1a7c03eabe1)
FetchContent_Declare(termdict GIT_REPOSITORY https://github.com/Kronuz/termdict.git GIT_TAG d7f5954ae84177c1587cc69a16a18d7911ee0501)
FetchContent_Declare(varint GIT_REPOSITORY https://github.com/Kronuz/varint.git GIT_TAG efed272ffb834d97e5d7424bb8f2fba5779938d4)
FetchContent_Declare(residency GIT_REPOSITORY https://github.com/Kronuz/residency.git GIT_TAG a0f7af930a30927cd1fe9c56bde254c29c3ba862)
# Stored blocks are LZ4 or zstd (format-14-kv D1d), through compressors' one-shot block codecs.
set(COMPRESSORS_DEFLATE OFF CACHE BOOL "" FORCE)
set(COMPRESSORS_LZ4 ON CACHE BOOL "" FORCE)
FetchContent_Declare(compressors GIT_REPOSITORY https://github.com/Kronuz/compressors.git GIT_TAG 4de3c206e0298142793d58fa0b391070661d7e37)
# The pinned releases make the segments' bytes the same on every platform, whatever LZ4 and
# zstd the system has.
set(COMPRESSORS_ZSTD_PINNED ON CACHE BOOL "" FORCE)
set(COMPRESSORS_LZ4_PINNED ON CACHE BOOL "" FORCE)
FetchContent_Declare(fusefilter GIT_REPOSITORY https://github.com/Kronuz/fusefilter.git GIT_TAG 0665ee0ea6aa8727f7f9bbc2bdbeb6dd2e180435)
# Index I/O goes through kronuz::journal::IO, from the completion library; completion::task, its
# coroutine seam, is what journal's turn driver runs on (no Asio).
set(COMPLETION_TASK ON CACHE BOOL "" FORCE)
set(COMPLETION_ASIO OFF CACHE BOOL "" FORCE)
FetchContent_Declare(completion GIT_REPOSITORY https://github.com/Kronuz/completion.git GIT_TAG 9289796612910bf2cb95d2cfa98094e46ae6a85e)
# The manifest log's block framing (manifest-log D2), and the turn log, its driver and host that a
# logged index writes through (standalone-turn-log D1); strata::group runs on the drivers.
FetchContent_Declare(journal GIT_REPOSITORY https://github.com/Kronuz/journal.git GIT_TAG 811d0ceca984a292393db3eb291103f6b98f2b43)
# Background work's threaded executor: one WorkPool per node, a WorkGroup per index.
FetchContent_Declare(workpool GIT_REPOSITORY https://github.com/Kronuz/workpool.git GIT_TAG 640c66bfebccae811377670a265b62f4878ede8a)
# strata::group's replication: consensus's Driver (docs/DRIVER.md, contract consensus:driver).
FetchContent_Declare(consensus GIT_REPOSITORY https://github.com/Kronuz/consensus.git GIT_TAG f6bc2785c1a04bacb9a856ef65f79a0012dde6b4)
# fst is termdict's; strata pins it so the dictionary's bytes do not drift.
FetchContent_MakeAvailable(fst task hashes crc32c residency varint termdict compressors fusefilter completion workpool journal consensus)

# strata::core: the lifecycle (index, segments, manifests, merges, checkpoints, budgets, files),
# the keys and stored sections, and the document layout. Search is prospect
# (https://github.com/Kronuz/prospect), a separate library on top of it.
add_library(strata_core INTERFACE)
target_include_directories(strata_core INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(strata_core INTERFACE cxx_std_20)
target_link_libraries(strata_core INTERFACE hashes::hashes crc32c::crc32c residency::residency varint::varint termdict::termdict fusefilter::fusefilter compressors::compressors completion::completion journal::journal task::task workpool::workpool)
add_library(strata::core ALIAS strata_core)

# strata::group (header-only): one replication group per shard on consensus's Driver, with its
# checkpoint bundle and file set (docs/mechanisms/replication-group.md).
add_library(strata_group INTERFACE)
target_link_libraries(strata_group INTERFACE strata::core consensus::consensus)
add_library(strata::group ALIAS strata_group)

# strata::placement (header-only): the root authority's records, placement and application on
# strata::group (docs/mechanisms/placement-root.md).
add_library(strata_placement INTERFACE)
target_link_libraries(strata_placement INTERFACE strata::group)
add_library(strata::placement ALIAS strata_placement)

# Core links none of prospect's libraries, directly or through the libraries it links (fst reaches it
# through termdict; docset, bitpack, analysis, unicode, snowball are search's alone).
function(strata_check_links target forbidden)
  set(seen "")
  set(queue "${target}")
  list(LENGTH queue pending)
  while(pending GREATER 0)
    list(POP_FRONT queue name)
    list(LENGTH queue pending)
    if(NOT TARGET "${name}")
      continue()
    endif()
    get_target_property(real "${name}" ALIASED_TARGET)
    if(real)
      set(name "${real}")
    endif()
    if(name IN_LIST seen)
      continue()
    endif()
    list(APPEND seen "${name}")
    get_target_property(links "${name}" INTERFACE_LINK_LIBRARIES)
    if(links)
      foreach(link IN LISTS links)
        string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" link "${link}")
        list(APPEND queue "${link}")
      endforeach()
    endif()
    list(LENGTH queue pending)
  endwhile()
  foreach(name IN LISTS forbidden)
    if(name IN_LIST seen)
      message(FATAL_ERROR "${target} links ${name}, a search-only library (links: ${seen})")
    endif()
  endforeach()
  message(STATUS "${target} links: ${seen}")
endfunction()
strata_check_links(strata_core "docset;bitpack;analysis;unicode;snowball")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  enable_testing()
  # faultlab's faultfs, the crash model the tests and benches run on (faultlab/faultfs.h); it
  # reuses the completion target declared above. Every target here links it.
  FetchContent_Declare(faultlab GIT_REPOSITORY https://github.com/Kronuz/faultlab.git GIT_TAG 1704d84029447c5c9d928e79a991a3f251d1be91)
  FetchContent_MakeAvailable(faultlab)
  link_libraries(faultlab::faultlab)
  add_executable(fields_test test/fields_test.cc)
  target_link_libraries(fields_test PRIVATE strata::core)
  add_test(NAME fields COMMAND fields_test)
  # A segment's field ids checked at each map (docs/mechanisms/field-check.md).
  add_executable(field_check_map_test test/field_check_map_test.cc)
  target_link_libraries(field_check_map_test PRIVATE strata::core)
  add_test(NAME field_check_map COMMAND field_check_map_test)
  add_executable(manifest_log_test test/manifest_log_test.cc)
  target_link_libraries(manifest_log_test PRIVATE strata::core)
  target_compile_definitions(manifest_log_test PRIVATE STRATA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
  add_test(NAME manifest_log COMMAND manifest_log_test)
  add_executable(merge_policy_test test/merge_policy_test.cc)
  target_link_libraries(merge_policy_test PRIVATE strata::core)
  add_test(NAME merge_policy COMMAND merge_policy_test)
  # strata::group's lone voter crashed at every point (quest group-core A1).
  add_executable(group_lone_voter_test test/group/lone_voter_test.cc)
  target_link_libraries(group_lone_voter_test PRIVATE strata::group)
  add_test(NAME group_crash_lone_voter COMMAND group_lone_voter_test)
  set_tests_properties(group_crash_lone_voter PROPERTIES TIMEOUT 1500)
  # The same crashes on parallel ingest's path: frozen buffers, writer-claimed builds, the sealed
  # checkpoint's two items (docs/design/parallel-ingest.md, A3).
  add_test(NAME group_crash_lone_voter_builds COMMAND group_lone_voter_test)
  set_tests_properties(group_crash_lone_voter_builds PROPERTIES TIMEOUT 1500 ENVIRONMENT STRATA_GROUP_BUILDS=1)
  # Three and five voters in process: one crash per schedule, space short on two replicas (A2).
  add_executable(group_voters_test test/group/voters_test.cc)
  target_link_libraries(group_voters_test PRIVATE strata::group)
  add_test(NAME group_voters COMMAND group_voters_test)
  set_tests_properties(group_voters PROPERTIES TIMEOUT 1500)
  # Two data voters and a witness: any one member lost, the log carried by the witness (group-heal A4).
  add_executable(group_witness_test test/group/witness_test.cc)
  target_link_libraries(group_witness_test PRIVATE strata::group)
  add_test(NAME group_witness COMMAND group_witness_test)
  # A damaged segment, manifest or set file fences its replica, which reinstalls (group-heal A3).
  add_executable(group_repair_test test/group/repair_test.cc)
  target_link_libraries(group_repair_test PRIVATE strata::group)
  add_test(NAME group_repair COMMAND group_repair_test)
  set_tests_properties(group_repair PROPERTIES TIMEOUT 1500)
  # A damaged segment found at open: eager_segments maps every segment there.
  add_test(NAME group_repair_eager COMMAND group_repair_test segment)
  set_tests_properties(group_repair_eager PROPERTIES TIMEOUT 300 ENVIRONMENT STRATA_EAGER_SEGMENTS=1)
  # The re-found through its marker; R's refusals change nothing (docs/design/refound.md, C4).
  add_executable(group_refound_test test/group/refound_test.cc)
  target_link_libraries(group_refound_test PRIVATE strata::group)
  add_test(NAME group_refound COMMAND group_refound_test)
  set_tests_properties(group_refound PROPERTIES TIMEOUT 600)
  # C1: a crash at every write of the re-found and the target's open, per flush mode.
  foreach(mode full plain)
    add_test(NAME group_refound_crash_${mode} COMMAND group_refound_test crash ${mode})
    set_tests_properties(group_refound_crash_${mode} PROPERTIES TIMEOUT 1800)
  endforeach()
  # A plain close, and an ordinary checkpoint under a clean close, then a power cut on one and two
  # disks: each checkpoint commit flushes both devices (docs/mechanisms/group-close.md).
  foreach(case close-cut checkpoint-cut)
    add_test(NAME group_refound_${case} COMMAND group_refound_test ${case} 16)
    set_tests_properties(group_refound_${case} PROPERTIES TIMEOUT 900)
  endforeach()
  # D196, D197 and D199: a running group's power cut, a pin release that would move strata's head
  # (it waits for the next checkpoint) and an install, on one and two plain disks.
  foreach(case running-cut release-cut)
    add_test(NAME group_refound_${case} COMMAND group_refound_test ${case} 8)
    set_tests_properties(group_refound_${case} PROPERTIES TIMEOUT 900)
  endforeach()
  # Every removal and rename after the record it relies on, cut on one and two plain disks
  # (docs/mechanisms/group-close.md, "Every removal and rename"); the reopen is sound and replays.
  foreach(case retire-cut quarantine-cut mid-cut kill-cut)
    add_test(NAME group_refound_${case} COMMAND group_refound_test ${case} 4)
    set_tests_properties(group_refound_${case} PROPERTIES TIMEOUT 1200)
  endforeach()
  # A rolled-over head is a rename only reclaim's point orders: losing it beside a kept removal is a
  # coin's draw (two disks, end 2), which 32 seeds reach (refound_mutants.py, reclaim-unordered).
  add_test(NAME group_refound_roll-cut COMMAND group_refound_test roll-cut)
  set_tests_properties(group_refound_roll-cut PROPERTIES TIMEOUT 1200)
  # The restart twins: a kill inside the damaged open's marking, and a killed re-found's
  # refound_finish, then a cut; row 7, a close that keeps a pin rather than move strata's head (each
  # case's own seeds; group-close.md, "Every removal and rename"); and the rule table's cells by
  # value (D199).
  foreach(case quarantine-kill-cut refound-kill-cut held-cut rule-table)
    add_test(NAME group_refound_${case} COMMAND group_refound_test ${case})
    set_tests_properties(group_refound_${case} PROPERTIES TIMEOUT 1200)
  endforeach()
  # The same cases on parallel ingest's path: small buffers whose builds run as chore-scheduler tasks
  # (STRATA_GROUP_BUILDS, test/group/group_catalog_borrow.hh; docs/design/parallel-ingest.md).
  foreach(case rule-table held-cut checkpoint-cut close-cut running-cut release-cut roll-cut)
    add_test(NAME group_refound_builds_${case} COMMAND group_refound_test ${case})
    set_tests_properties(group_refound_builds_${case} PROPERTIES TIMEOUT 1200 ENVIRONMENT STRATA_GROUP_BUILDS=1)
  endforeach()
  # A learner installs a pinned pack and file set through the Driver's install surface (group-heal A1).
  add_executable(group_install_test test/group/install_test.cc)
  target_link_libraries(group_install_test PRIVATE strata::group)
  add_test(NAME group_install COMMAND group_install_test)
  # An install's activation as readers see it, and cut at each of its steps (install-activation.md).
  add_executable(group_install_activation_test test/group/install_activation_test.cc)
  target_link_libraries(group_install_activation_test PRIVATE strata::group)
  foreach(case reads crash plain)
    add_test(NAME group_install_activation_${case} COMMAND group_install_activation_test ${case})
  endforeach()
  # An install's activation answers the waiters its image covers (install-activation.md).
  add_executable(group_adopt_waiters_test test/group/adopt_waiters_test.cc)
  target_link_libraries(group_adopt_waiters_test PRIVATE strata::group)
  foreach(case quorum reader unregistered)
    add_test(NAME group_adopt_waiters_${case} COMMAND group_adopt_waiters_test ${case})
  endforeach()
  # A placed proposal's quorum wait, and read_applied's, end at their token (group-propose-wait.md).
  add_executable(group_propose_token_test test/group/propose_token_test.cc)
  target_link_libraries(group_propose_token_test PRIVATE strata::group)
  foreach(case deadline early suspend late read race)
    add_test(NAME group_propose_token_${case} COMMAND group_propose_token_test ${case})
  endforeach()
  # An install lands the learner's index on its bundle (docs/design/journal-binding.md D5, C2).
  add_executable(group_install_bundle_test test/group/install_bundle_test.cc)
  target_link_libraries(group_install_bundle_test PRIVATE strata::group)
  foreach(case restart busy seal seal-damage)
    add_test(NAME group_install_bundle_${case} COMMAND group_install_bundle_test ${case})
    set_tests_properties(group_install_bundle_${case} PROPERTIES TIMEOUT 600)
  endforeach()
  # C5: quorum write latency under periodic checkpoints with an install in flight
  # (bench/group/ab.sh); STRATA_GROUP_BENCH_BASE names a directory of strata/group headers to
  # build the same bench against as group_checkpoint_latency_base.
  add_executable(group_checkpoint_latency bench/group/checkpoint_latency.cc)
  target_link_libraries(group_checkpoint_latency PRIVATE strata::group)
  set(STRATA_GROUP_BENCH_BASE "" CACHE PATH "strata/group headers for the bench's base build")
  if(STRATA_GROUP_BENCH_BASE)
    add_executable(group_checkpoint_latency_base bench/group/checkpoint_latency.cc)
    target_include_directories(group_checkpoint_latency_base BEFORE PRIVATE ${STRATA_GROUP_BENCH_BASE})
    target_link_libraries(group_checkpoint_latency_base PRIVATE strata::group)
  endif()
  # The re-found's cost (docs/design/refound.md, C6): lone voters re-founded on real directories.
  add_executable(refound_cost bench/refound/refound_cost.cc)
  target_link_libraries(refound_cost PRIVATE strata::group)
  # What an idle open group holds, on real directories (A6); frames counted, the frame pool off
  # so a freed frame leaves the heap count (the pool's cache is per thread, not per group).
  add_executable(group_footprint_test test/group/footprint_test.cc)
  find_package(Backtrace)  # libexecinfo on FreeBSD, libc elsewhere
  target_link_libraries(group_footprint_test PRIVATE strata::group ${Backtrace_LIBRARIES})
  target_compile_definitions(group_footprint_test PRIVATE TASK_COUNT_FRAMES=1 TASK_FRAME_POOL=0)
  add_test(NAME group_footprint COMMAND group_footprint_test)
  set_tests_properties(group_footprint PROPERTIES SKIP_RETURN_CODE 77)  # a sanitizer owns operator new
  # The file set beside strata in one directory, each leaving the other's names alone (A6, D111).
  add_executable(group_file_set_test test/group/file_set_test.cc)
  target_link_libraries(group_file_set_test PRIVATE strata::group)
  add_test(NAME group_file_set COMMAND group_file_set_test)
  # Apply off the loop, close and capture against apply (A5, A10); threads under TSan.
  # An open over a log that ends before the index's durable head refuses (docs/mechanisms/group-open.md).
  add_executable(group_journal_behind_test test/group/journal_behind_test.cc)
  target_link_libraries(group_journal_behind_test PRIVATE strata::group)
  foreach(case clean-stop crash missing sound stable leftover-stage predates-term)
    add_test(NAME group_journal_behind_${case} COMMAND group_journal_behind_test ${case})
    set_tests_properties(group_journal_behind_${case} PROPERTIES TIMEOUT 300)
  endforeach()

  add_executable(group_lifetime_test test/group/lifetime_test.cc)
  target_link_libraries(group_lifetime_test PRIVATE strata::group)
  add_test(NAME group_lifetime COMMAND group_lifetime_test)
  set_tests_properties(group_lifetime PROPERTIES TIMEOUT 1500)
  add_test(NAME group_lifetime_reopen_turn COMMAND group_lifetime_test reopen-turn)
  # The group's build wait: a worker's build running past the stall parks the entry, and its end
  # resumes it, before and after the park (parallel-ingest D4; the test hook is this target's only).
  add_executable(group_build_wait_test test/group/build_wait_test.cc)
  target_link_libraries(group_build_wait_test PRIVATE strata::group)
  target_compile_definitions(group_build_wait_test PRIVATE STRATA_GROUP_TEST_HOOKS=1)
  add_test(NAME group_build_wait COMMAND group_build_wait_test)
  set_tests_properties(group_build_wait PROPERTIES TIMEOUT 300)
  # The same with loop and chore on inline_schedulers the test's thread drives (a build's end wakes
  # them through post_call).
  add_test(NAME group_build_wait_inline COMMAND group_build_wait_test inline)
  set_tests_properties(group_build_wait_inline PROPERTIES TIMEOUT 300)
  # A group's close in the mode its caller names (docs/mechanisms/group-close.md).
  add_executable(group_close_mode_test test/group/group_close_mode_test.cc)
  target_link_libraries(group_close_mode_test PRIVATE strata::group)
  foreach(case modes created)
    add_test(NAME group_close_mode_${case} COMMAND group_close_mode_test ${case})
    set_tests_properties(group_close_mode_${case} PROPERTIES TIMEOUT 300)
  endforeach()
  # A group on its catalog slot's index: the borrow, close_payload outside the lease, and each
  # close and failed open through the catalog (D169), one test per case.
  add_executable(group_catalog_test test/group/group_catalog_test.cc)
  target_link_libraries(group_catalog_test PRIVATE strata::group)
  add_test(NAME group_catalog COMMAND group_catalog_test borrow)
  set_tests_properties(group_catalog PROPERTIES TIMEOUT 300)
  foreach(case failed-open attach sweep bound replace bare-commit-crash pin-check)
    string(REPLACE "-" "_" name "${case}")
    add_test(NAME group_catalog_${name} COMMAND group_catalog_test ${case})
    set_tests_properties(group_catalog_${name} PROPERTIES TIMEOUT 300)
  endforeach()
  add_executable(core_kv_test test/core_kv_test.cc)
  target_link_libraries(core_kv_test PRIVATE strata::core)
  add_test(NAME core_kv COMMAND core_kv_test)
  add_executable(keys_fuse_test test/keys_fuse_test.cc)
  target_link_libraries(keys_fuse_test PRIVATE strata::core)
  add_test(NAME keys_fuse COMMAND keys_fuse_test)
  # The flush's memory: records sized up front and borrowed from the buffer, the segment streamed.
  # The write buffer: lanes, records, the version map, freeze, installs, the lease's check-in.
  add_executable(write_buffer_test test/write_buffer_test.cc)
  target_link_libraries(write_buffer_test PRIVATE strata::core)
  add_test(NAME write_buffer COMMAND write_buffer_test)
  add_executable(write_buffer_reads_test test/write_buffer_reads_test.cc)
  target_link_libraries(write_buffer_reads_test PRIVATE strata::core)
  add_test(NAME write_buffer_reads COMMAND write_buffer_reads_test)
  add_executable(flush_memory_test test/flush_memory_test.cc)
  target_link_libraries(flush_memory_test PRIVATE strata::core)
  add_test(NAME flush_memory COMMAND flush_memory_test)
  # A merge streams its stored section: the same bytes as the whole-section merge, bounded memory.
  add_executable(merge_stream_test test/merge_stream_test.cc)
  target_link_libraries(merge_stream_test PRIVATE strata::core)
  add_test(NAME merge_stream COMMAND merge_stream_test)
  # The buffer's key and docid maps in 8-byte slots: collisions, growth, and the entry cap.
  add_executable(compact_slots_test test/compact_slots_test.cc)
  target_link_libraries(compact_slots_test PRIVATE strata::core)
  add_test(NAME compact_slots COMMAND compact_slots_test)
  add_executable(flush_alloc_test test/flush_alloc_test.cc)
  target_link_libraries(flush_alloc_test PRIVATE strata::core)
  add_test(NAME flush_alloc COMMAND flush_alloc_test)
  # The key-ordered scan (docs/design/format-14-kv.md D3), over faultfs and mapped segments.
  add_executable(scan_test test/scan_test.cc)
  target_link_libraries(scan_test PRIVATE strata::core)
  add_test(NAME scan COMMAND scan_test)
  add_test(NAME scan_mapped COMMAND scan_test)
  set_tests_properties(scan_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  # Format 14's step 1 (docs/design/format-14-kv.md): fixtures, index_sort, key order, blocks,
  # codecs, and key-ordered merges; and gets that allocate nothing (an allocation-counting build).
  add_executable(key_index_test test/key_index_test.cc)
  target_link_libraries(key_index_test PRIVATE strata::core)
  add_test(NAME key_index COMMAND key_index_test)
  add_executable(format14_test test/format14_test.cc)
  target_link_libraries(format14_test PRIVATE strata::core)
  target_compile_definitions(format14_test PRIVATE STRATA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
  add_test(NAME format14 COMMAND format14_test)
  add_executable(reader_check_test test/reader_check_test.cc)
  target_link_libraries(reader_check_test PRIVATE strata::core)
  add_test(NAME reader_check COMMAND reader_check_test)
  add_executable(get_alloc_test test/get_alloc_test.cc)
  target_link_libraries(get_alloc_test PRIVATE strata::core)
  add_test(NAME get_alloc COMMAND get_alloc_test)
  add_test(NAME get_alloc_mapped COMMAND get_alloc_test)
  set_tests_properties(get_alloc_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  # The lifecycle on the document layout, as prospect's suites run it on the search layout
  # (docs/status/core-lifecycle-tests.md): media faults, reclamation, the directory, crash and
  # power loss, background merges, and the index's operations. Core headers only.
  add_executable(media_test test/media_test.cc)
  target_link_libraries(media_test PRIVATE strata::core)
  add_test(NAME media COMMAND media_test)
  add_executable(reclaim_test test/reclaim_test.cc)
  target_link_libraries(reclaim_test PRIVATE strata::core)
  add_test(NAME reclaim COMMAND reclaim_test)
  add_test(NAME reclaim_bg_crash COMMAND reclaim_test bg)
  add_executable(reclaim_backlog_test test/reclaim_backlog_test.cc)
  target_link_libraries(reclaim_backlog_test PRIVATE strata::core)
  add_test(NAME reclaim_backlog COMMAND reclaim_backlog_test)
  add_test(NAME reclaim_backlog_mapped COMMAND reclaim_backlog_test)
  set_tests_properties(reclaim_backlog_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  # A view held across refresh(): faultfs aborts if its file is truncated (shared-reader D7).
  add_test(NAME reclaim_backlog_view COMMAND reclaim_backlog_test view)
  # Reclaim's deletes on the host's executor: posted, failed, drained, closed, crashed.
  add_executable(reclaim_bg_test test/reclaim_bg_test.cc)
  target_link_libraries(reclaim_bg_test PRIVATE strata::core)
  add_test(NAME reclaim_bg COMMAND reclaim_bg_test)
  add_test(NAME reclaim_bg_mapped COMMAND reclaim_bg_test)
  set_tests_properties(reclaim_bg_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  # apply() leaves no partial state when a stage-1 segment read throws (CT-R5).
  # Standalone durability through the turn log (docs/design/standalone-turn-log.md): the command
  # codec's fixtures, the open record and its seal, V at the barrier, and crash cases.
  add_executable(standalone_turn_log_test test/standalone_turn_log_test.cc)
  target_link_libraries(standalone_turn_log_test PRIVATE strata::core)
  target_compile_definitions(standalone_turn_log_test PRIVATE STRATA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
  add_test(NAME standalone_turn_log COMMAND standalone_turn_log_test)
  # Group commit: a closed loop of writers rides one barrier each (rocksdb-parity D5).
  add_executable(test_barrier_cohort test/test_barrier_cohort.cc)
  target_link_libraries(test_barrier_cohort PRIVATE strata::core)
  add_test(NAME barrier_cohort COMMAND test_barrier_cohort)
  # kv_strata's sync batch: one transaction, one record and one barrier (bench/kv/kv_strata.hh).
  add_executable(kv_strata_batch_test test/kv_strata_batch_test.cc)
  target_include_directories(kv_strata_batch_test PRIVATE bench/kv)
  target_link_libraries(kv_strata_batch_test PRIVATE strata::core)
  add_test(NAME kv_strata_batch COMMAND kv_strata_batch_test)
  # Logged indexes reopened at L = 1, 3, 2 with power cuts (docs/design/rocksdb-parity.md D10 item 2).
  add_executable(test_reopen_loops test/test_reopen_loops.cc)
  target_include_directories(test_reopen_loops PRIVATE bench/kv)
  target_link_libraries(test_reopen_loops PRIVATE strata::core)
  add_test(NAME reopen_loops COMMAND test_reopen_loops)
  # The tolerant open: a damaged block loses only the indexes whose head misses its bound (A2).
  add_executable(test_reopen_damaged test/test_reopen_damaged.cc)
  target_link_libraries(test_reopen_damaged PRIVATE strata::core)
  add_test(NAME reopen_damaged COMMAND test_reopen_damaged)
  # An idle index's checkpoint moves forward while another writes 10 x retain_segments segments;
  # the log keeps at most retain + spare + 1 segment files (rocksdb-parity D2's test).
  add_executable(test_checkpoint_window test/test_checkpoint_window.cc)
  target_link_libraries(test_checkpoint_window PRIVATE strata::core)
  add_test(NAME checkpoint_window COMMAND test_checkpoint_window)
  # Read-your-writes under ack=none: the owner reads at applied, views at V (rocksdb-parity A1).
  add_executable(test_ryw test/test_ryw.cc)
  target_link_libraries(test_ryw PRIVATE strata::core)
  add_test(NAME ryw COMMAND test_ryw)
  # Transactions past command_bytes stream as chunk records, all or nothing (rocksdb-parity A3).
  add_executable(test_large_tx test/test_large_tx.cc)
  target_link_libraries(test_large_tx PRIVATE strata::core)
  add_test(NAME large_tx COMMAND test_large_tx)
  add_executable(apply_atomic_test test/apply_atomic_test.cc)
  target_link_libraries(apply_atomic_test PRIVATE strata::core)
  add_test(NAME apply_atomic COMMAND apply_atomic_test)
  add_executable(retention_test test/retention_test.cc)
  target_link_libraries(retention_test PRIVATE strata::core)
  add_test(NAME retention COMMAND retention_test)
  add_test(NAME retention_mapped COMMAND retention_test)
  set_tests_properties(retention_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  add_executable(lifecycle_test test/lifecycle_test.cc)
  target_link_libraries(lifecycle_test PRIVATE strata::core)
  add_test(NAME lifecycle COMMAND lifecycle_test)
  add_executable(digest_streams test/digest_streams.cc)
  target_link_libraries(digest_streams PRIVATE strata::core)
  add_test(NAME digest_streams COMMAND digest_streams 8)
  add_executable(ingest_identity test/ingest_identity.cc)
  target_link_libraries(ingest_identity PRIVATE strata::core)
  add_test(NAME ingest_identity COMMAND ingest_identity 6)
  add_executable(parallel_ingest_test test/parallel_ingest_test.cc)
  target_link_libraries(parallel_ingest_test PRIVATE strata::core)
  add_test(NAME parallel_ingest COMMAND parallel_ingest_test)
  # Power cuts on the same path: the sealed commit, a post-seal install, a failed build's retry (A3).
  add_executable(parallel_ingest_crash_test test/parallel_ingest_crash_test.cc)
  target_link_libraries(parallel_ingest_crash_test PRIVATE strata::core)
  add_test(NAME parallel_ingest_crash COMMAND parallel_ingest_crash_test)
  add_executable(background_merge_test test/background_merge_test.cc)
  target_link_libraries(background_merge_test PRIVATE strata::core)
  add_test(NAME background_merge COMMAND background_merge_test)
  # A close settles its merges and an open reclaims what no kept generation names
  # (docs/mechanisms/merges-settle-at-stop.md), with power cuts across both.
  add_executable(merges_settle_test test/merges_settle_test.cc)
  target_link_libraries(merges_settle_test PRIVATE strata::core)
  add_test(NAME merges_settle COMMAND merges_settle_test)
  # options::defer_io (docs/mechanisms/defer-io.md): apply() makes no device call; owed flushes,
  # drains and chores run later as the host's chores. And the WorkPool executor binding.
  add_executable(defer_io_test test/defer_io_test.cc)
  target_link_libraries(defer_io_test PRIVATE strata::core)
  add_test(NAME defer_io COMMAND defer_io_test)
  add_test(NAME defer_io_mapped COMMAND defer_io_test)
  set_tests_properties(defer_io_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  add_executable(work_pool_executor_test test/work_pool_executor_test.cc)
  target_link_libraries(work_pool_executor_test PRIVATE strata::core)
  add_test(NAME work_pool_executor COMMAND work_pool_executor_test)
  add_executable(index_test test/index_test.cc)
  target_link_libraries(index_test PRIVATE strata::core)
  add_test(NAME index COMMAND index_test)
  # The same lifecycles over mapped segments: faultfs maps files, and aborts when a file is
  # truncated below a live mapping. Fewer crash points than the read-path runs, to fit the
  # sanitizer jobs' hour.
  foreach(t index reclaim lifecycle background_merge flush_memory)
    add_test(NAME ${t}_mapped COMMAND ${t}_test)
    set_tests_properties(${t}_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  endforeach()
  add_test(NAME reclaim_bg_crash_mapped COMMAND reclaim_test bg)
  set_tests_properties(reclaim_bg_crash_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1;STRATA_CRASH_POINTS=150")
  set_tests_properties(reclaim_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1;STRATA_CRASH_POINTS=150")
  set_tests_properties(lifecycle_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1;STRATA_CRASH_POINTS=1000;STRATA_BG_CRASH_POINTS=200")
  # The shared reader's core (docs/design/shared-reader.md step 1): the hazard registry, its
  # ordering litmus (native; it must also catch a weakened order on x86_64, so it runs alone),
  # the copy-on-write live bits, merge sources, and snapshot reads; then the views, their
  # retention and close, and the write lease (items 3 and 5); read and mapped.
  add_executable(hazard_test test/hazard_test.cc)
  target_link_libraries(hazard_test PRIVATE strata::core)
  add_test(NAME hazard COMMAND hazard_test)
  add_executable(hazard_litmus_test test/hazard_litmus_test.cc)
  target_link_libraries(hazard_litmus_test PRIVATE strata::core)
  add_test(NAME hazard_litmus COMMAND hazard_litmus_test)
  set_tests_properties(hazard_litmus PROPERTIES RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
  # The cold tier's step 1 (docs/design/cold-tier.md D2, D9, D11): records and bodies installed by
  # compare-exchange, the map points' failure rules, faultfs-injected failures.
  add_executable(cold_segment_test test/cold_segment_test.cc)
  target_link_libraries(cold_segment_test PRIVATE strata::core)
  add_test(NAME cold_segment COMMAND cold_segment_test)
  # The cold tier's step 1, item 5 (docs/design/cold-tier.md D3, D10, K5): demote(), promote() and
  # verdict::map_owed under defer_io, with faultfs-injected failures and crash points.
  add_executable(warm_test test/warm_test.cc)
  target_link_libraries(warm_test PRIVATE strata::core)
  add_test(NAME warm COMMAND warm_test)
  # The cold tier's step 2, item 1 (docs/design/cold-tier.md D3, D10; S1, S2): the per-index unleased
  # count and close_ready().
  add_executable(index_prereq_test test/index_prereq_test.cc)
  target_link_libraries(index_prereq_test PRIVATE strata::core)
  add_test(NAME index_prereq COMMAND index_prereq_test)
  # The cold tier's step 2, item 2 (docs/design/cold-tier.md D6; S3): the process-wide resource
  # budget, and an IO that counts its descriptors, vnodes and maps on it.
  add_executable(resource_budget_test test/resource_budget_test.cc)
  target_link_libraries(resource_budget_test PRIVATE strata::core)
  add_test(NAME resource_budget COMMAND resource_budget_test)
  add_executable(counted_io_test test/counted_io_test.cc)
  target_link_libraries(counted_io_test PRIVATE strata::core)
  add_test(NAME counted_io COMMAND counted_io_test)
  # The catalog's slots, table, pins and the word's protocol (cold-tier D4; S4).
  add_executable(catalog_test test/catalog_test.cc)
  target_link_libraries(catalog_test PRIVATE strata::core)
  add_test(NAME catalog COMMAND catalog_test)
  add_executable(catalog_stress_test test/catalog_stress_test.cc)
  target_link_libraries(catalog_stress_test PRIVATE strata::core)
  add_test(NAME catalog_stress COMMAND catalog_stress_test)
  add_executable(catalog_policy_test test/catalog_policy_test.cc)
  target_link_libraries(catalog_policy_test PRIVATE strata::core)
  add_test(NAME catalog_policy COMMAND catalog_policy_test)
  # The policy alone (catalog_detail::s3fifo), one test per case.
  foreach(case fifo_order ghost_to_main pick_queue evict_order kept_round limits requeue_refused unlink_any)
    add_test(NAME catalog_policy_${case} COMMAND catalog_policy_test ${case})
  endforeach()
  add_executable(catalog_s8_test test/catalog_s8_test.cc)
  target_link_libraries(catalog_s8_test PRIVATE strata::core)
  add_test(NAME catalog_s8_smoke COMMAND catalog_s8_test t099 t12s)
  set_tests_properties(catalog_s8_smoke PROPERTIES ENVIRONMENT "S8_SCALE=20")
  # The wake, chore pins and the bound (cold-tier D5; S5, S6).
  add_executable(catalog_wake_test test/catalog_wake_test.cc)
  target_link_libraries(catalog_wake_test PRIVATE strata::core)
  add_test(NAME catalog_wake COMMAND catalog_wake_test)
  # The sweep and shutdown (cold-tier D5, D6; S7).
  add_executable(catalog_sweep_test test/catalog_sweep_test.cc)
  target_link_libraries(catalog_sweep_test PRIVATE strata::core)
  add_test(NAME catalog_sweep COMMAND catalog_sweep_test)
  # A begun close's booked relief never covers counts its index already dropped (docs/perf/flakes.md).
  add_executable(catalog_relief_test test/catalog_relief_test.cc)
  target_link_libraries(catalog_relief_test PRIVATE strata::core)
  add_test(NAME catalog_relief COMMAND catalog_relief_test)
  # The host interface for X-POOL (cold-tier D4, D5; F1 to F6; S10 to S16, C17).
  add_executable(catalog_host_test test/catalog_host_test.cc)
  target_link_libraries(catalog_host_test PRIVATE strata::core)
  add_test(NAME catalog_host COMMAND catalog_host_test)
  # Waiters whose frames die, and cancelled pins (X-POOL step 2 review CR1, CR2; task's D8).
  add_executable(catalog_teardown_test test/catalog_teardown_test.cc)
  target_link_libraries(catalog_teardown_test PRIVATE strata::core)
  add_test(NAME catalog_teardown COMMAND catalog_teardown_test)
  # A delivery never touches a scheduler torn down after its waiter's frame was destroyed.
  add_executable(catalog_post_lifetime_test test/catalog_post_lifetime_test.cc)
  target_link_libraries(catalog_post_lifetime_test PRIVATE strata::core)
  add_test(NAME catalog_post_lifetime COMMAND catalog_post_lifetime_test)
  # A start on a scheduler from any thread takes a spawn's place on its own thread (group kick).
  add_executable(spawn_from_any_test test/spawn_from_any_test.cc)
  target_link_libraries(spawn_from_any_test PRIVATE strata::core)
  add_test(NAME spawn_from_any COMMAND spawn_from_any_test)
  add_executable(shared_read_test test/shared_read_test.cc)
  target_link_libraries(shared_read_test PRIVATE strata::core)
  add_test(NAME shared_read COMMAND shared_read_test)
  add_test(NAME shared_read_mapped COMMAND shared_read_test)
  set_tests_properties(shared_read_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  add_executable(shared_view_test test/shared_view_test.cc)
  target_link_libraries(shared_view_test PRIVATE strata::core)
  add_test(NAME shared_view COMMAND shared_view_test)
  add_test(NAME shared_view_mapped COMMAND shared_view_test 2)
  set_tests_properties(shared_view_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  # install() maps only files the target owns: a live source's reclaim leaves it readable.
  add_executable(install_own_test test/install_own_test.cc)
  target_link_libraries(install_own_test PRIVATE strata::core)
  add_test(NAME install_own COMMAND install_own_test)
  add_test(NAME install_own_mapped COMMAND install_own_test)
  set_tests_properties(install_own_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  # install()'s reopen: a host error neither fences nor counts as media; write damage surfaces at read.
  add_executable(install_errors_test test/install_errors_test.cc)
  target_link_libraries(install_errors_test PRIVATE strata::core)
  add_test(NAME install_errors COMMAND install_errors_test)
  add_test(NAME install_errors_mapped COMMAND install_errors_test)
  set_tests_properties(install_errors_mapped PROPERTIES ENVIRONMENT "FAULTLAB_MAP=1")
  add_executable(directory_test test/directory_test.cc)
  target_link_libraries(directory_test PRIVATE strata::core)
  target_compile_definitions(directory_test PRIVATE STRATA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures")
  add_test(NAME directory COMMAND directory_test "${CMAKE_CURRENT_BINARY_DIR}/directory-state")
  # The directory lock again on tmpfs, where Linux has one (/dev/shm); the test checks it is.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND IS_DIRECTORY /dev/shm)
    string(MD5 directory_id "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME directory_tmpfs COMMAND directory_test "/dev/shm/strata-directory-${directory_id}" tmpfs)
  endif()
  # Fuzz targets: each target's checked-in corpus replays as a test in every build; with
  # STRATA_FUZZ (Clang) the libFuzzer binaries build too.
  option(STRATA_FUZZ "Build the libFuzzer targets (Clang)" OFF)
  foreach(target stored manifest_log manifest_log_file command)
    add_executable(fuzz_${target}_replay fuzz/fuzz_${target}.cc fuzz/replay.cc)
    target_link_libraries(fuzz_${target}_replay PRIVATE strata::core)
    add_test(NAME fuzz_${target}_replay COMMAND fuzz_${target}_replay "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/${target}")
    if(STRATA_FUZZ)
      add_executable(fuzz_${target} fuzz/fuzz_${target}.cc)
      target_link_libraries(fuzz_${target} PRIVATE strata::core)
      target_compile_options(fuzz_${target} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
      target_link_options(fuzz_${target} PRIVATE -fsanitize=fuzzer,address,undefined)
    endif()
  endforeach()
  # basic_index's subobjects' tests: one CMake file per subobject (test/index/*.cmake).
  file(GLOB index_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test/index/*.cmake")
  foreach(index_test ${index_tests})
    include("${index_test}")
  endforeach()
  # strata::placement's tests: one CMake file per part (test/placement/*.cmake).
  file(GLOB placement_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test/placement/*.cmake")
  foreach(placement_test ${placement_tests})
    include("${placement_test}")
  endforeach()
  # Compatibility within one major (test/compat/*.cmake; docs/mechanisms/compatibility.md).
  file(GLOB compat_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test/compat/*.cmake")
  foreach(compat_test ${compat_tests})
    include("${compat_test}")
  endforeach()
  # The boundary (docs/design/core-split.md): every core header compiled alone, in a translation
  # unit of its own, with only strata::core's include root and libraries. core_boundary builds
  # with everything else, so a header that is not self-contained or reaches outside core fails
  # the build; its ctest entry rebuilds it, and core_boundary_negative proves the check can fail.
  file(GLOB core_headers CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/include/strata/core/*.hh")
  set(core_boundary_sources "")
  foreach(header ${core_headers})
    string(REPLACE "/" "_" unit "${header}")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/core_boundary/${unit}.cc" CONTENT "#include \"${header}\"\n")
    list(APPEND core_boundary_sources "${CMAKE_CURRENT_BINARY_DIR}/core_boundary/${unit}.cc")
  endforeach()
  set_source_files_properties(${core_boundary_sources} PROPERTIES GENERATED TRUE)
  add_library(core_boundary OBJECT ${core_boundary_sources})
  target_link_libraries(core_boundary PRIVATE strata::core)
  add_test(NAME core_boundary COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --config $<CONFIG> --target core_boundary)
  # A search header is not found from core's include root.
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/core_boundary/negative.cc" CONTENT "#include \"prospect/format.hh\"\n")
  add_library(core_boundary_negative OBJECT EXCLUDE_FROM_ALL "${CMAKE_CURRENT_BINARY_DIR}/core_boundary/negative.cc")
  set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/core_boundary/negative.cc" PROPERTIES GENERATED TRUE)
  target_link_libraries(core_boundary_negative PRIVATE strata::core)
  add_test(NAME core_boundary_negative COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --config $<CONFIG> --target core_boundary_negative)
  set_tests_properties(core_boundary_negative PROPERTIES PASS_REGULAR_EXPRESSION "prospect/format.hh.* file not found|prospect/format.hh.*No such file")
  set_tests_properties(core_boundary core_boundary_negative PROPERTIES RUN_SERIAL TRUE)
  add_test(NAME core_includes COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/include/strata/core -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_core_includes.cmake)
  add_test(NAME core_includes_negative COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/core_includes_bad -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_core_includes.cmake)
  set_tests_properties(core_includes_negative PROPERTIES PASS_REGULAR_EXPRESSION "\\.\\./search/exact\\.hh")
  # The key-value benchmark's strata driver (bench/kv, rocksdb-survey.md section 4): the document
  # layout on strata::core.
  # The shared reader's per-acquire cost (docs/design/shared-reader.md T3, its single-index arm).
  add_executable(shared_reader_acquire bench/shared_reader/acquire.cc)
  target_link_libraries(shared_reader_acquire PRIVATE strata::core)
  # The chunked registry against the fixed one it replaced (shared-reader.md revision 4).
  add_executable(shared_reader_registry bench/shared_reader/registry.cc)
  target_link_libraries(shared_reader_registry PRIVATE strata::core)
  # The catalog's pin and unpin on the hottest key, by key and by handle (cold-tier item 5b's smoke A/B).
  add_executable(catalog_pin_smoke bench/catalog_pin/pin_smoke.cc)
  target_link_libraries(catalog_pin_smoke PRIVATE strata::core)
  target_compile_definitions(catalog_pin_smoke PRIVATE STRATA_ITEM5B)
  # The cost of one idle open index (docs/perf/idle-index.md); the second build counts the heap.
  add_executable(idle_index bench/idle_index/idle_index.cc)
  target_link_libraries(idle_index PRIVATE strata::core)
  # Replaces global operator new, which TSan's runtime owns; backtrace() is in libexecinfo on FreeBSD.
  if(NOT "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_RELWITHDEBINFO} ${CMAKE_EXE_LINKER_FLAGS}" MATCHES "sanitize=thread")
    add_executable(idle_index_count bench/idle_index/idle_index.cc)
    target_link_libraries(idle_index_count PRIVATE strata::core)
    target_compile_definitions(idle_index_count PRIVATE IDLE_COUNT)
    target_compile_options(idle_index_count PRIVATE -fno-omit-frame-pointer)
    if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
      target_link_libraries(idle_index_count PRIVATE execinfo)
    endif()
  endif()
  # T8 (fields-and-keys): the field table's bytes written and resident bytes (bench/field_table).
  if(NOT "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_RELWITHDEBINFO} ${CMAKE_EXE_LINKER_FLAGS}" MATCHES "sanitize")
    add_executable(field_table_bench bench/field_table/field_table.cc)
    target_link_libraries(field_table_bench PRIVATE strata::core)
  endif()
  add_executable(kv_strata bench/kv/kv_strata.cc)
  target_link_libraries(kv_strata PRIVATE strata::core)
  # rocksdb-parity D2 item 2's floor: checkpoints and bytes written at 10k logged indexes.
  add_executable(checkpoint_floor bench/kv/probes/rocksdb-parity/checkpoint-floor.cc)
  target_link_libraries(checkpoint_floor PRIVATE strata::core)
  # format-14-kv's micro-prototypes (bench/kv/proto): block layouts and codecs, the decoded-block
  # cache, the buffer's sorted view, and the current buffer's bytes per record. Off by default, so
  # no other build fetches what they use; LZ4 is the pinned one strata links.
  option(STRATA_KV_PROTO "Build format-14-kv's micro-prototypes (bench/kv/proto)" OFF)
  # The deterministic simulator (docs/mechanisms/simulator.md): its own project under sim/.
  set(SIMULATION_TESTS ON)
  add_subdirectory(sim)
  # strata::group's whole suite in one build (test/group/suite.sh): every group_*_test here and
  # the simulator's group_sim_test.
  get_property(group_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  list(FILTER group_test_targets INCLUDE REGEX "^group_.*_test$")
  add_custom_target(group_tests)
  add_dependencies(group_tests ${group_test_targets})
  if(TARGET group_sim_test)
    add_dependencies(group_tests group_sim_test)
  endif()
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND STRATA_KV_PROTO)
  add_executable(kv_proto_blocks EXCLUDE_FROM_ALL bench/kv/proto/blocks.cc)
  target_link_libraries(kv_proto_blocks PRIVATE termdict::termdict zstd::libzstd lz4::lz4)
  target_compile_features(kv_proto_blocks PRIVATE cxx_std_20)
  add_executable(kv_proto_cached EXCLUDE_FROM_ALL bench/kv/proto/cached.cc)
  target_link_libraries(kv_proto_cached PRIVATE termdict::termdict zstd::libzstd lz4::lz4)
  target_compile_features(kv_proto_cached PRIVATE cxx_std_20)
  find_package(Threads REQUIRED)
  add_executable(kv_proto_cache EXCLUDE_FROM_ALL bench/kv/proto/cache.cc)
  target_link_libraries(kv_proto_cache PRIVATE Threads::Threads)
  target_compile_features(kv_proto_cache PRIVATE cxx_std_20)
  # cpp-btree (Apache 2.0) is the buffer prototype's alone; it has no CMake project, so making it
  # available only fetches its headers.
  FetchContent_Declare(cpp_btree GIT_REPOSITORY https://github.com/Kronuz/cpp-btree.git GIT_TAG 45c8206c6217997b8bd6f0029712a783a21826c0)
  FetchContent_MakeAvailable(cpp_btree)
  add_executable(kv_proto_buffer EXCLUDE_FROM_ALL bench/kv/proto/buffer.cc)
  target_include_directories(kv_proto_buffer PRIVATE ${cpp_btree_SOURCE_DIR})
  target_compile_features(kv_proto_buffer PRIVATE cxx_std_20)
  add_executable(kv_proto_bufmem EXCLUDE_FROM_ALL bench/kv/proto/bufmem.cc)
  target_link_libraries(kv_proto_bufmem PRIVATE strata::core)
endif()

# Copyright (c) 2026 The B3Coin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/license/mit/.

# This library is deliberately NOT linked by bitcoin_node, bitcoin_common,
# the wallet or Qt. Only the explicit default-OFF foundation test gate uses it.
add_library(flowmesh2_foundations STATIC mailbox.cpp read_slot.cpp)
target_link_libraries(flowmesh2_foundations PRIVATE core_interface bitcoin_util)
target_compile_options(flowmesh2_foundations PRIVATE
  $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-Wthread-safety;-Werror=thread-safety>
)

add_executable(test_flowmesh2_foundations foundation_tests.cpp read_slot_tests.cpp)
target_link_libraries(test_flowmesh2_foundations PRIVATE
  core_interface flowmesh2_foundations bitcoin_util bitcoin_consensus
)
target_compile_options(test_flowmesh2_foundations PRIVATE
  $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-Wthread-safety;-Werror=thread-safety>
)
add_test(NAME flowmesh2_foundations COMMAND test_flowmesh2_foundations)
set_tests_properties(flowmesh2_foundations PROPERTIES TIMEOUT 60 LABELS "flowmesh2;isolated;foundation")

# ---------------------------------------------------------------------------
# Rebirth outline (branch `rebirth`): see ARCHITECTURE.md and TODO.md.
# The C1 block above stays byte-identical. Everything below exists only with
# BUILD_FLOWMESH2=ON, which the top-level CMakeLists.txt accepts only together
# with BUILD_TESTS=ON and BUILD_FLOWMESH2_FOUNDATION_TESTS=ON. The optional
# regtest settlement build links only the isolated verification library into B3.
if(BUILD_FLOWMESH2)
  if(NOT TARGET Python3::Interpreter)
    message(FATAL_ERROR "BUILD_FLOWMESH2 requires a Python 3 interpreter for the flowmesh2 lint CTests")
  endif()

  # Linked PRIVATE by every fm2 target: lock annotations are errors on Clang,
  # and an ignored [[nodiscard]] Result is an error on every compiler. Clang
  # up to 20 reports a discarded [[nodiscard]] type under -Wunused-result;
  # Apple clang 21 reports it under -Wunused-value, so both are errors.
  add_library(fm2_warnings INTERFACE)
  target_compile_options(fm2_warnings INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-Wthread-safety;-Werror=thread-safety;-Werror=unused-value>
    $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang,GNU>:-Werror=unused-result>
    $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/we4834>
  )

  # core/: deterministic value types, codecs, tagged hashes, the provisional
  # profile, the error model and code registries, signed actions, slot
  # bodies, outcomes, facts, certificates, seat sets, the account leaf and
  # the shared nonce and fee spec functions, and the commitment v0 value
  # types (state_root). bitcoin_consensus provides hash.cpp, uint256.cpp and pubkey.cpp
  # (XOnlyPubKey::VerifySchnorr); bitcoin_crypto provides SHA-256 and BLS;
  # secp256k1 is the BIP340 verifier behind pubkey.cpp.
  add_library(fm2_types STATIC
    core/account_leaf.cpp
    core/action.cpp
    core/amount.cpp
    core/anchor_proof.cpp
    core/body.cpp
    core/certificate.cpp
    core/codes.cpp
    core/facts.cpp
    core/fee_math.cpp
    core/hashes.cpp
    core/ids.cpp
    core/market.cpp
    core/merkle.cpp
    core/native_withdrawal.cpp
    core/nonce_rule.cpp
    core/outcome.cpp
    core/params.cpp
    core/result.cpp
    core/seat_set.cpp
    core/slot.cpp
    core/state_root.cpp
  )
  target_link_libraries(fm2_types
    PRIVATE
      core_interface
      fm2_warnings
      secp256k1
    PUBLIC
      bitcoin_consensus
      bitcoin_crypto
      bitcoin_util
  )

  # Application core (fm2_core). ledger/ (slice R5): the deterministic shared
  # spot ledger, its nonce windows and state commitment v0, in namespace
  # flowmesh2::ledger. engine/ (slice R6): the order book, the A2 sweep and
  # the residual-cross detection, in namespace flowmesh2::engine; engine.cpp
  # (slice R7): the canonical order, the validity predicate and the slot
  # phases. storage/ (slice R8): record framing, journals, strict commit,
  # durability tokens and the signer and commit logs, in namespace
  # flowmesh2::storage; crc32c frames the records. state/ (slice R9): the
  # core state, committed heads, slot candidates, the single-writer state
  # owner and decision replay, in namespace flowmesh2::state. chain/ (slice
  # R10): the chain adapter seam and the b3d adapter stubs, in namespace
  # flowmesh2::chain. agreement/ (slice R10): the capped agreement messages,
  # the Agreement and SafetyRules interfaces and the PBFT, leader,
  # inclusion-list, restart-fence and evidence stubs, in namespace
  # flowmesh2::agreement. read/ (slice R11): immutable slot views and the
  # read service over the C1 ReadSlot, in namespace flowmesh2::read; the
  # C1 library flowmesh2_foundations joins here (unchanged; guard rule 6).
  # admission/ (slice R12): admission A0..A10, the bounded action pool
  # and the budget policy interface, in namespace flowmesh2::admission.
  # net/ (slice R13): the service lanes over C1 BoundedMailboxes, the
  # client API contract, the in-process API and the HTTPS + SSE stub, the
  # seat mesh interface and the in-process mesh, TCP mesh, short-ID and
  # sentry stubs, in namespace flowmesh2::net. bridge/, futures/ and
  # governance/ (slice R13): the product boundaries, every method a stub,
  # in namespaces flowmesh2::bridge, ::futures and ::governance. fm2_verify never links it (guard rule 4), and it
  # never links bitcoin_common (guard rule 4).
  add_library(fm2_core STATIC
    admission/admission.cpp
    admission/budget.cpp
    admission/pool.cpp
    agreement/digests.cpp
    agreement/evidence.cpp
    agreement/inclusion.cpp
    agreement/leader.cpp
    agreement/messages.cpp
    agreement/pbft.cpp
    agreement/restart_fence.cpp
    bridge/bridge_manager.cpp
    bridge/checkpoint.cpp
    bridge/forced_exit.cpp
    chain/b3d_adapter.cpp
    chain/chain_adapter.cpp
    engine/book.cpp
    engine/engine.cpp
    engine/matcher.cpp
    engine/residual.cpp
    futures/futures.cpp
    governance/governance.cpp
    ledger/ledger.cpp
    ledger/nonce_window.cpp
    ledger/state_commitment.cpp
    net/client_api.cpp
    net/in_process_api.cpp
    net/in_process_mesh.cpp
    net/lanes.cpp
    net/seat_mesh.cpp
    net/sentry.cpp
    net/short_id.cpp
    net/stream_hub.cpp
    net/sync.cpp
    read/read_service.cpp
    read/views.cpp
    seat/seat_node.cpp
    state/candidate.cpp
    state/replay.cpp
    state/state_owner.cpp
    storage/commit_log.cpp
    storage/file_journal.cpp
    storage/journal.cpp
    storage/journal_commit.cpp
    storage/log_writer.cpp
    storage/memory_journal.cpp
    storage/record.cpp
    storage/seat_signer.cpp
    storage/signer_log.cpp
    storage/snapshot_store.cpp
  )
  target_link_libraries(fm2_core
    PRIVATE
      core_interface
      crc32c
      fm2_warnings
    PUBLIC
      flowmesh2_foundations
      fm2_types
  )

  # verify/ (slice R11): b3verify, the engine-off client verifier
  # (certificates, outcomes, account leaves, fills, balance transitions and
  # EXPIRED proofs), in namespace flowmesh2::verify. It links fm2_types and
  # bitcoin_crypto only: never fm2_core (guard rules 3 and 4), so a client
  # can verify without the engine, the ledger or storage.
  add_library(fm2_verify STATIC
    verify/b3verify.cpp
    verify/regtest_checkpoint.cpp
  )
  target_link_libraries(fm2_verify
    PRIVATE
      core_interface
      fm2_warnings
    PUBLIC
      fm2_types
      bitcoin_crypto
  )

  # Optional regtest B3 validation uses only deterministic types and proofs.
  if(ENABLE_REGTEST_SETTLEMENT)
    target_sources(bitcoin_node PRIVATE ../node/fm2_regtest_checkpoint.cpp ../node/fm2_regtest_payout.cpp)
    target_sources(bitcoin_node PRIVATE ../node/fm2_derived_undo.cpp)
    target_compile_definitions(bitcoin_common PRIVATE B3_REGTEST_SETTLEMENT)
    target_compile_definitions(bitcoin_node PRIVATE B3_REGTEST_SETTLEMENT)
    target_link_libraries(bitcoin_node PRIVATE fm2_verify)
  endif()

  # netio/ (stage 2, M4-NET-01): the TCP seat mesh, in namespaces
  # flowmesh2::netio (channel, handshake) and flowmesh2::net (the
  # TcpSeatMesh declared in net/tcp_mesh.h). It links bitcoin_common for the
  # ElligatorSwift ECDH, the BIP340 transport signatures and the socket
  # helpers, which fm2_core may not link (guard rule 4); only executables
  # and the tests link fm2_netio, never fm2_core, fm2_verify or fm2_types.
  # Since M5-API-01 it also holds the HTTPS + SSE API (libevent's evhttp over
  # bufferevent_openssl; OpenSSL and libevent are REQUIRED by the top-level
  # build whenever BUILD_TESTS is on, so they are not new dependencies).
  add_library(fm2_netio STATIC
    netio/api_json.cpp
    netio/b3_regtest_feed.cpp
    netio/bip324_session.cpp
    netio/genesis_doc.cpp
    netio/https_sse_api.cpp
    netio/local_files.cpp
    netio/mesh_handshake.cpp
    netio/tcp_mesh.cpp
  )
  target_link_libraries(fm2_netio
    PRIVATE
      core_interface
      fm2_warnings
      $<$<PLATFORM_ID:Windows>:advapi32>
    PUBLIC
      fm2_core
      bitcoin_common
      bitcoin_crypto
      univalue
      OpenSSL::SSL
      OpenSSL::Crypto
      libevent::core
      libevent::extra
      libevent::openssl
      $<TARGET_NAME_IF_EXISTS:libevent::pthreads>
  )

  # dev/ (slice R10): REGTEST-only dev components, in namespace
  # flowmesh2::dev: the scripted fake chain adapter and the k = 1 dev
  # certifier (O-10); since slice R12 also the unlimited dev budget. Every dev header has
  # #error unless FM2_DEV_COMPONENTS is defined, and fm2_dev defines it
  # PUBLIC, so only targets that link fm2_dev (the tests, later the
  # simulator) can include one. fm2_core never links fm2_dev, and guard rule
  # 3 fails if fm2_core or fm2_verify defines a dev symbol.
  add_library(fm2_dev STATIC
    dev/dev_budget.cpp
    dev/dev_certifier.cpp
    dev/dev_chain_file.cpp
    dev/fake_chain.cpp
  )
  target_compile_definitions(fm2_dev PUBLIC FM2_DEV_COMPONENTS)
  target_link_libraries(fm2_dev
    PRIVATE
      core_interface
      crc32c
      fm2_warnings
    PUBLIC
      fm2_core
  )

  # Regtest tools (stage 2 step 5, M5-NODE-01; DEV ONLY): fm2-keygen writes a
  # cluster's genesis.json and seat keys, fm2-devchain is the faucet over the
  # shared dev chain file. Both link fm2_dev and fm2_netio; no executable
  # here links bitcoin_node (guard rule 3: no V1 flowmesh:: symbol).
  add_executable(fm2_keygen dev/fm2_keygen_main.cpp)
  add_windows_application_manifest(fm2_keygen)
  set_target_properties(fm2_keygen PROPERTIES OUTPUT_NAME fm2-keygen)
  target_link_libraries(fm2_keygen PRIVATE core_interface fm2_warnings fm2_dev fm2_netio fm2_verify)
  add_executable(fm2_devchain dev/fm2_devchain_main.cpp)
  set_target_properties(fm2_devchain PROPERTIES OUTPUT_NAME fm2-devchain)
  target_link_libraries(fm2_devchain PRIVATE core_interface fm2_warnings fm2_dev fm2_netio)

  # daemon/ (stage 2 step 5, M5-NODE-01): fm2d, one seat as a process over
  # file journals, the TCP mesh and the HTTPS + SSE API. REGTEST only in this
  # stage: it links fm2_dev for the synthetic block source and dev budget.
  # The source feeds B3dFinalizedAdapter. Never bitcoin_node (guard rule 3).
  add_executable(fm2_daemon daemon/fm2d_main.cpp)
  add_windows_application_manifest(fm2_daemon)
  set_target_properties(fm2_daemon PROPERTIES OUTPUT_NAME fm2d)
  target_link_libraries(fm2_daemon PRIVATE core_interface fm2_warnings fm2_dev fm2_netio fm2_verify)

  # cli/ (stage 2 step 6, M5-CLI-01): the client's parts (the durable outbox
  # over storage::FileJournal, the pinned TLS client, the reply JSON parser,
  # the trust inputs and b3verify checks, the BIP340 key) and the fm2-cli
  # binary. Never fm2_dev: a client has no dev components. Not a
  # deterministic directory; signs with CKey::SignSchnorr (the stage 2
  # report flags that guard rule 7 does not name it).
  add_library(fm2_clilib STATIC
    cli/https_client.cpp
    cli/outbox.cpp
    cli/reply_json.cpp
    cli/signer.cpp
    cli/trust.cpp
  )
  target_link_libraries(fm2_clilib
    PRIVATE
      core_interface
      fm2_warnings
    PUBLIC
      fm2_core
      fm2_verify
      fm2_netio
      bitcoin_common
      univalue
      OpenSSL::SSL
      OpenSSL::Crypto
  )
  add_executable(fm2_cli cli/fm2_cli_main.cpp)
  add_windows_application_manifest(fm2_cli)
  set_target_properties(fm2_cli PROPERTIES OUTPUT_NAME fm2-cli)
  target_link_libraries(fm2_cli PRIVATE core_interface fm2_warnings fm2_clilib)

  # sim/ (slice R14): the deterministic simulator and the walking skeleton,
  # in namespace flowmesh2::sim. FakeClock and the seeded Scheduler are the
  # only clock and randomness of a run; the TraceRecorder observes the
  # journals, the seat signer and the chain authority; SimNode composes one
  # node from the real components and the REGTEST dev certifier; SimClient
  # keeps exact signed bytes and verifies with b3verify (fm2_verify);
  # scenario runs the walking skeleton of ARCHITECTURE.md section 14. Not a
  # deterministic directory by guard rule (it owns the seeded
  # FastRandomContext), and like dev/ and test/ it may sign (guard rule 7).
  # bitcoin_common only for CKey (the clients' TEST keys). Nothing outside
  # the tests and the fm2-sim CLI links it.
  add_library(fm2_simlib STATIC
    sim/cluster.cpp
    sim/cluster_scenario.cpp
    sim/scenario.cpp
    sim/scheduler.cpp
    sim/sim_client.cpp
    sim/sim_node.cpp
    sim/trace.cpp
  )
  target_link_libraries(fm2_simlib
    PRIVATE
      core_interface
      fm2_warnings
    PUBLIC
      fm2_dev
      fm2_core
      fm2_verify
      bitcoin_common
      secp256k1
  )

  # The fm2-sim CLI (slice R14): runs the walking-skeleton variants over a
  # seed range and prints sorted-key JSON; exit 0 only if every manifest
  # check ran and passed.
  add_executable(fm2_sim_cli sim/fm2_sim_main.cpp)
  set_target_properties(fm2_sim_cli PROPERTIES OUTPUT_NAME fm2-sim)
  target_link_libraries(fm2_sim_cli PRIVATE core_interface fm2_warnings fm2_simlib)

  # Boost.Test suite of the outline. Every case is listed in test/INVENTORY.txt.
  add_executable(test_flowmesh2
    test/main.cpp
    test/account_leaf_tests.cpp
    test/admission_precedence_tests.cpp
    test/admission_tests.cpp
    test/action_tests.cpp
    test/agreement_tests.cpp
    test/amount_tests.cpp
    test/authority_tests.cpp
    test/b3d_adapter_tests.cpp
    test/body_tests.cpp
    test/book_tests.cpp
    test/budget_tests.cpp
    test/candidate_tests.cpp
    test/canonical_order_tests.cpp
    test/certificate_tests.cpp
    test/chain_adapter_tests.cpp
    test/cli_tests.cpp
    test/codec_tests.cpp
    test/codes_tests.cpp
    test/commit_log_tests.cpp
    test/commitment_tests.cpp
    test/dev_certifier_tests.cpp
    test/durable_tests.cpp
    test/engine_property_tests.cpp
    test/engine_tests.cpp
    test/evidence_tests.cpp
    test/facts_tests.cpp
    test/fake_chain_tests.cpp
    test/fee_math_tests.cpp
    test/file_journal_tests.cpp
    test/genesis_doc_tests.cpp
    test/hashes_tests.cpp
    test/https_sse_tests.cpp
    test/ids_tests.cpp
    test/in_process_api_tests.cpp
    test/journal_tests.cpp
    test/lanes_tests.cpp
    test/ledger_property_tests.cpp
    test/ledger_tests.cpp
    test/market_tests.cpp
    test/matcher_reference_tests.cpp
    test/matcher_tests.cpp
    test/merkle_tests.cpp
    test/messages_tests.cpp
    test/nonce_rule_tests.cpp
    test/nonce_window_tests.cpp
    test/outcome_tests.cpp
    test/pbft_tests.cpp
    test/params_tests.cpp
    test/pool_tests.cpp
    test/read_tests.cpp
    test/record_tests.cpp
    test/replay_tests.cpp
    test/result_tests.cpp
    test/seat_mesh_tests.cpp
    test/short_id_tests.cpp
    test/seat_set_tests.cpp
    test/seat_signer_tests.cpp
    test/signer_log_tests.cpp
    test/sim_cluster_tests.cpp
    test/sim_node_tests.cpp
    test/sim_scheduler_tests.cpp
    test/sim_trace_tests.cpp
    test/sim_walking_skeleton_tests.cpp
    test/slot_tests.cpp
    test/state_owner_tests.cpp
    test/state_root_tests.cpp
    test/stream_hub_tests.cpp
    test/stub_inventory_tests.cpp
    test/sync_tests.cpp
    test/tcp_mesh_tests.cpp
    test/validate_slot_tests.cpp
    test/verify_tests.cpp
  )
  # bitcoin_common only for CKey (test/util/keys.h signs with test keys); the
  # fm2 libraries never link it (guard rule 4).
  target_link_libraries(test_flowmesh2 PRIVATE
    core_interface
    fm2_warnings
    fm2_clilib
    fm2_netio
    fm2_simlib
    fm2_dev
    fm2_core
    fm2_verify
    fm2_types
    bitcoin_common
    bitcoin_consensus
    bitcoin_util
    secp256k1
    univalue
    Boost::headers
  )
  # Tests that read tracked files (the profile JSON, the repository-wide tag
  # scan) find the source tree through FM2_SOURCE_ROOT; tests that write files
  # (the file journal, slice R8) use FM2_TEST_TMP_DIR.
  set(FM2_TEST_TMP ${CMAKE_BINARY_DIR}/fm2-test-tmp)
  target_compile_definitions(test_flowmesh2 PRIVATE
    FM2_SOURCE_ROOT="${PROJECT_SOURCE_DIR}"
    FM2_TEST_TMP_DIR="${FM2_TEST_TMP}"
  )

  set(FM2_CONTRIB ${PROJECT_SOURCE_DIR}/contrib/flowmesh2)

  # Every CTest TIMEOUT below is a plain-build figure times FM2_TEST_TIMEOUT_SCALE.
  # A sanitizer build runs the same tests several times slower (TSan 5 to 15
  # times), and the CI runner is slower than a developer machine: the first
  # sanitizer jobs on the branch (runs 44057193801 and 44089611835) failed
  # `ctest -L flowmesh2` with no sanitizer report, test_flowmesh2 alone taking
  # 95 s under TSan on an Apple M-series against the 120 s limit (review of
  # 2026-11-16, item 11). The CI job's own 30-minute step stays the outer bound.
  # Discard defaults cached by the previous implementation. A legacy explicit
  # 1 or 6 is indistinguishable from its default; reapply it with
  # -UFM2_TEST_TIMEOUT_SCALE -DFM2_TEST_TIMEOUT_SCALE=<n> on the first configure.
  get_property(fm2_scale_help CACHE FM2_TEST_TIMEOUT_SCALE PROPERTY HELPSTRING)
  if(fm2_scale_help STREQUAL "Multiplier of every flowmesh2 CTest TIMEOUT (1 for a plain build, 6 when SANITIZERS is set)"
     AND "$CACHE{FM2_TEST_TIMEOUT_SCALE}" MATCHES "^[16]$")
    unset(FM2_TEST_TIMEOUT_SCALE CACHE)
  endif()
  # Derive the default each time so it follows SANITIZERS on reconfigure.
  if(NOT DEFINED FM2_TEST_TIMEOUT_SCALE)
    if(SANITIZERS)
      set(FM2_TEST_TIMEOUT_SCALE 6)
    else()
      set(FM2_TEST_TIMEOUT_SCALE 1)
    endif()
  endif()
  if(NOT FM2_TEST_TIMEOUT_SCALE MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "FM2_TEST_TIMEOUT_SCALE must be a positive integer (got '${FM2_TEST_TIMEOUT_SCALE}')")
  endif()
  function(fm2_test_timeout test_name plain_seconds)
    math(EXPR fm2_scaled "${plain_seconds} * ${FM2_TEST_TIMEOUT_SCALE}")
    set_tests_properties(${test_name} PROPERTIES TIMEOUT ${fm2_scaled})
  endfunction()
  message(STATUS "flowmesh2 CTest timeouts scaled by ${FM2_TEST_TIMEOUT_SCALE}")

  # The simulator (slice R14): every variant for seeds 1..32 must pass its
  # manifest, and two CLI runs must print the same bytes.
  add_test(NAME flowmesh2_sim COMMAND fm2_sim_cli --scenario all --seeds 1-32)
  set_tests_properties(flowmesh2_sim PROPERTIES LABELS "flowmesh2;isolated;outline;sim")
  fm2_test_timeout(flowmesh2_sim 600)
  add_test(NAME flowmesh2_sim_cli_determinism
    COMMAND ${CMAKE_COMMAND}
      -DSIM=$<TARGET_FILE:fm2_sim_cli>
      -DWORKDIR=${FM2_TEST_TMP}/sim_determinism
      "-DSIM_ARGS=--scenario;all;--seeds;1-8"
      -P ${FM2_CONTRIB}/sim_determinism.cmake
  )
  set_tests_properties(flowmesh2_sim_cli_determinism PROPERTIES LABELS "flowmesh2;isolated;outline;sim")
  fm2_test_timeout(flowmesh2_sim_cli_determinism 600)

  add_test(NAME flowmesh2_unit COMMAND test_flowmesh2 --log_level=test_suite)
  set_tests_properties(flowmesh2_unit PROPERTIES LABELS "flowmesh2;isolated;outline")
  fm2_test_timeout(flowmesh2_unit 120)

  # The inventory runs Boost twice. Each child gets the same budget as the
  # standalone unit test, including the sanitizer multiplier.
  get_test_property(flowmesh2_unit TIMEOUT fm2_boost_run_timeout)
  add_test(NAME flowmesh2_inventory
    COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/check_inventory.py
      --binary $<TARGET_FILE:test_flowmesh2>
      --inventory ${CMAKE_CURRENT_SOURCE_DIR}/test/INVENTORY.txt
      --workdir ${FM2_TEST_TMP}/inventory
      --run-timeout=${fm2_boost_run_timeout}
      --selftest
  )
  set_tests_properties(flowmesh2_inventory PROPERTIES LABELS "flowmesh2;isolated;outline;lint")
  fm2_test_timeout(flowmesh2_inventory 300)
  # The inventory executes the same Boost cases using the same scratch paths.
  set_tests_properties(flowmesh2_unit flowmesh2_inventory PROPERTIES RESOURCE_LOCK flowmesh2_boost_tmp)

  # Four fm2d on regtest (M5-NODE-01): keygen, the dev chain faucet, four seats
  # that heartbeat and agree, a deposit seen on every seat, a seat killed and
  # restarted that catches up. The driver names no CMake target (guard rule 4).
  add_test(NAME flowmesh2_e2e_regtest
    COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/e2e_regtest.py
      --keygen $<TARGET_FILE:fm2_keygen>
      --devchain $<TARGET_FILE:fm2_devchain>
      --fm2d $<TARGET_FILE:fm2_daemon>
      --cli $<TARGET_FILE:fm2_cli>
      --workdir ${FM2_TEST_TMP}/e2e
      --dev-finality-depth 1
  )
  set_tests_properties(flowmesh2_e2e_regtest PROPERTIES LABELS "flowmesh2;isolated;outline;e2e")
  fm2_test_timeout(flowmesh2_e2e_regtest 300)

  add_test(NAME flowmesh2_todo_lint
    COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/check_todo.py
      --todo ${CMAKE_CURRENT_SOURCE_DIR}/TODO.md
      --workdir ${FM2_TEST_TMP}/todo_lint
      --selftest
  )
  set_tests_properties(flowmesh2_todo_lint PROPERTIES LABELS "flowmesh2;isolated;outline;lint")
  fm2_test_timeout(flowmesh2_todo_lint 60)

  # -------------------------------------------------------------------------
  # Guards (slice R2): contrib/flowmesh2/check_guards.py, seven rules.
  if(NOT CMAKE_NM OR NOT CMAKE_AR)
    message(FATAL_ERROR "BUILD_FLOWMESH2 needs CMAKE_NM and CMAKE_AR for the flowmesh2 guard CTests")
  endif()

  add_test(NAME flowmesh2_guards
    COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/check_guards.py
      --root ${PROJECT_SOURCE_DIR}
      --source
      --nm ${CMAKE_BINARY_DIR} --config $<CONFIG> --nm-tool ${CMAKE_NM}
  )
  set_tests_properties(flowmesh2_guards PROPERTIES LABELS "flowmesh2;isolated;outline;lint;guards")
  fm2_test_timeout(flowmesh2_guards 300)

  add_test(NAME flowmesh2_guards_selftest
    COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/test_check_guards.py
      --root ${PROJECT_SOURCE_DIR}
      --workdir ${FM2_TEST_TMP}/guards_selftest
      --cxx ${CMAKE_CXX_COMPILER} --ar ${CMAKE_AR} --nm-tool ${CMAKE_NM}
  )
  set_tests_properties(flowmesh2_guards_selftest PROPERTIES LABELS "flowmesh2;isolated;outline;lint;guards")
  fm2_test_timeout(flowmesh2_guards_selftest 300)

  # Evidence tool (slice R2): contrib/flowmesh2/evidence.py run/verify.
  add_test(NAME flowmesh2_evidence_selftest
    COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/test_evidence.py
      --workdir ${FM2_TEST_TMP}/evidence_selftest
  )
  set_tests_properties(flowmesh2_evidence_selftest PROPERTIES LABELS "flowmesh2;isolated;outline;lint;evidence")
  fm2_test_timeout(flowmesh2_evidence_selftest 300)

  # Compile-fail controls (slice R2), Clang only: the lock control needs
  # Clang's thread-safety analysis. Each negative control is built twice, as
  # is (must fail with the diagnostic named in the file) and with
  # FM2_COMPILE_FAIL_FIXED (must compile), so the failure is exactly the
  # planted violation. The positive control uses the same flags and must
  # compile. All of them are EXCLUDE_FROM_ALL object libraries that only the
  # CTest builds; contrib/flowmesh2/check_negative_compile.py drives it.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(fm2_compile_fail_targets fm2_cf_positive_control)
    add_library(fm2_cf_positive_control OBJECT EXCLUDE_FROM_ALL test/compile_fail/positive_control.cpp)
    foreach(fm2_case IN ITEMS tsa_missing_lock ignored_result forge_token sign_without_intent forge_receipt apply_without_receipt malformed_task_id)
      add_library(fm2_cf_${fm2_case} OBJECT EXCLUDE_FROM_ALL test/compile_fail/${fm2_case}.cpp)
      add_library(fm2_cf_${fm2_case}_fixed OBJECT EXCLUDE_FROM_ALL test/compile_fail/${fm2_case}.cpp)
      target_compile_definitions(fm2_cf_${fm2_case}_fixed PRIVATE FM2_COMPILE_FAIL_FIXED)
      list(APPEND fm2_compile_fail_targets fm2_cf_${fm2_case} fm2_cf_${fm2_case}_fixed)
    endforeach()
    set(fm2_compile_fail_objects "")
    foreach(fm2_target IN LISTS fm2_compile_fail_targets)
      target_link_libraries(${fm2_target} PRIVATE core_interface fm2_warnings fm2_types)
      list(APPEND fm2_compile_fail_objects --object "${fm2_target}=$<TARGET_OBJECTS:${fm2_target}>")
    endforeach()

    add_test(NAME flowmesh2_negative_compile
      COMMAND ${Python3_EXECUTABLE} -I -B ${FM2_CONTRIB}/check_negative_compile.py
        --cmake ${CMAKE_COMMAND}
        --build-dir ${CMAKE_BINARY_DIR}
        --config $<CONFIG>
        --cases-dir ${CMAKE_CURRENT_SOURCE_DIR}/test/compile_fail
        --workdir ${FM2_TEST_TMP}/negative_compile
        ${fm2_compile_fail_objects}
    )
    # RUN_SERIAL: the test drives the build system of this build directory.
    set_tests_properties(flowmesh2_negative_compile PROPERTIES
      RUN_SERIAL TRUE LABELS "flowmesh2;isolated;outline;negative_compile"
    )
    fm2_test_timeout(flowmesh2_negative_compile 900)
  endif()

  # Sanitizer canaries (slice R2), default OFF. One deliberately defective
  # program per sanitizer in SANITIZERS. Each must exit non-zero with its
  # sanitizer's report before any ctest result of the build is trusted; CI
  # (.github/workflows/flowmesh2.yml) and contrib/flowmesh2/evidence.py
  # (`run --expect nonzero`) run them first. Not CTests, so a canary can never
  # count as a passing test. Sources live outside src/flowmesh2/ because they
  # break the guard rules on purpose.
  option(FLOWMESH2_SANITIZER_CANARIES "Build the flowmesh2 sanitizer canaries (each must exit non-zero)." OFF)
  if(FLOWMESH2_SANITIZER_CANARIES)
    set(fm2_canaries "")
    if(SANITIZERS MATCHES "(^|,)address($|,)")
      list(APPEND fm2_canaries asan)
    endif()
    if(SANITIZERS MATCHES "(^|,)undefined($|,)")
      list(APPEND fm2_canaries ubsan)
    endif()
    if(SANITIZERS MATCHES "(^|,)thread($|,)")
      list(APPEND fm2_canaries tsan)
    endif()
    if(NOT fm2_canaries)
      message(FATAL_ERROR "FLOWMESH2_SANITIZER_CANARIES=ON needs SANITIZERS to contain address, undefined or thread (got '${SANITIZERS}')")
    endif()
    foreach(fm2_canary IN LISTS fm2_canaries)
      add_executable(fm2_canary_${fm2_canary} ${PROJECT_SOURCE_DIR}/contrib/flowmesh2/canaries/${fm2_canary}_canary.cpp)
      target_link_libraries(fm2_canary_${fm2_canary} PRIVATE core_interface)
    endforeach()
    message(STATUS "flowmesh2 sanitizer canaries: ${fm2_canaries}")
  endif()

  # -------------------------------------------------------------------------
  # KEEP THIS SECTION LAST: it enumerates every target of this directory.
  #
  # fm2_all builds every fm2 library and executable (check_guards.py --nm
  # requires each of them to exist). fm2_libs.manifest lists every target of
  # this directory (BUILDSYSTEM_TARGETS, so none can be left out) with its
  # type, file, objects and link closure; check_guards.py --nm reads it for
  # rules 3 and 4.
  #
  # fm2_link_closure() walks LINK_LIBRARIES and INTERFACE_LINK_LIBRARIES at
  # configure time. Every token of a generator expression that names a target
  # counts, so the closure over-approximates, which is the safe direction for
  # an exclusion check.
  function(fm2_link_closure target out_var)
    set(closure "")
    set(queue "${target}")
    while(queue)
      list(POP_FRONT queue current)
      get_target_property(aliased ${current} ALIASED_TARGET)
      if(aliased)
        set(current ${aliased})
      endif()
      if(current IN_LIST closure)
        continue()
      endif()
      list(APPEND closure ${current})
      get_target_property(imported ${current} IMPORTED)
      if(imported)
        set(props INTERFACE_LINK_LIBRARIES)
      else()
        set(props LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
      endif()
      foreach(prop IN LISTS props)
        get_target_property(value ${current} ${prop})
        if(NOT value)
          continue()
        endif()
        string(REPLACE "::" "@@" text "${value}")
        string(REGEX REPLACE "[$<>:,;\"]" " " text "${text}")
        string(REPLACE "@@" "::" text "${text}")
        string(REGEX MATCHALL "[^ \t\n]+" tokens "${text}")
        foreach(token IN LISTS tokens)
          if(TARGET ${token})
            list(APPEND queue ${token})
          endif()
        endforeach()
      endforeach()
    endwhile()
    set(${out_var} "${closure}" PARENT_SCOPE)
  endfunction()

  get_property(fm2_dir_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  add_custom_target(fm2_all)
  set(fm2_manifest "# Generated by src/flowmesh2/CMakeLists.txt; read by contrib/flowmesh2/check_guards.py --nm.\n")
  string(APPEND fm2_manifest "format\tfm2-libs-manifest/1\n")
  foreach(tgt IN LISTS fm2_dir_targets)
    get_target_property(type ${tgt} TYPE)
    get_target_property(excluded ${tgt} EXCLUDE_FROM_ALL)
    if(excluded)
      set(in_all 0)
    else()
      set(in_all 1)
    endif()
    if(type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|EXECUTABLE)$")
      set(file "$<TARGET_FILE:${tgt}>")
      if(NOT excluded)
        add_dependencies(fm2_all ${tgt})
      endif()
    else()
      set(file "-")
    endif()
    string(APPEND fm2_manifest "target\t${tgt}\t${type}\t${in_all}\t${file}\n")
    if(type STREQUAL "STATIC_LIBRARY")
      string(APPEND fm2_manifest "objects\t${tgt}\t$<JOIN:$<TARGET_OBJECTS:${tgt}>,\t>\n")
    endif()
    if(NOT type STREQUAL "UTILITY")
      fm2_link_closure(${tgt} fm2_closure)
      list(JOIN fm2_closure "\t" fm2_closure_text)
      string(APPEND fm2_manifest "closure\t${tgt}\t${fm2_closure_text}\n")
    endif()
  endforeach()
  string(APPEND fm2_manifest "end\n")
  get_property(fm2_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(fm2_multi_config)
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/fm2_libs-$<CONFIG>.manifest" CONTENT "${fm2_manifest}")
  else()
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/fm2_libs.manifest" CONTENT "${fm2_manifest}")
  endif()
endif()

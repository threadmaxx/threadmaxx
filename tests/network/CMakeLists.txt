set(THREADMAXX_NETWORK_TESTS
    test_network_version
    test_network_bitstream_roundtrip
    test_network_bitstream_varuint
    test_network_bitstream_overflow
    test_network_bitstream_align
    test_network_loopback_send_receive
    test_network_loopback_loss
    test_network_loopback_reorder
    test_network_loopback_determinism
    test_network_handshake
    test_network_session_unique
    test_network_sequence_wrap
    test_network_input_delivery
    test_network_input_ack
    test_network_input_under_loss
    test_network_snapshot_roundtrip
    test_network_snapshot_oversize
    test_network_snapshot_schema
    test_network_decoder_malicious_length
    test_network_delta_smoke
    test_network_delta_correctness
    test_network_delta_under_loss
    test_network_rollback_input_history
    test_network_rollback_snapshot_history
    test_network_rollback_capacity_overflow
    test_network_prediction_basic
    test_network_prediction_misprediction
    test_network_prediction_smoothing
    test_network_interest_distance
    test_network_interest_enter_exit
    test_network_interest_explicit
    test_network_commit_hash_match
    test_network_commit_hash_mismatch
    test_network_udp_smoke
    test_network_soak_loopback
    test_network_peer_summary
)

foreach(test ${THREADMAXX_NETWORK_TESTS})
    add_executable(${test} ${test}.cpp)
    target_link_libraries(${test} PRIVATE threadmaxx::network)
    target_include_directories(${test} PRIVATE ${CMAKE_SOURCE_DIR}/tests)
    set_target_properties(${test} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    if (NOT MSVC)
        target_compile_options(${test} PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    add_test(NAME network.${test} COMMAND ${test})
    # AUDIT §7.2 — wall-clock ceiling so a remote-DoS / hang regression
    # (e.g. the §10.1 unbounded-length decoders) fails instead of
    # hanging ctest forever.
    set_tests_properties(network.${test} PROPERTIES TIMEOUT 120)
endforeach()

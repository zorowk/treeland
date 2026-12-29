treeland_add_protocol_test(
    NAME treeland_output_group_manager_v1
    XML "${TREELAND_PROTOCOLS_DATA_DIR}/treeland-output-group-manager-unstable-v1.xml"
    SETUP "${CMAKE_CURRENT_SOURCE_DIR}/setup.cpp"
    CLIENT "${CMAKE_CURRENT_SOURCE_DIR}/treeland-output-group-manager-v1.c"
    EXTRA_XMLS
        "${TREELAND_PROTOCOLS_DATA_DIR}/treeland-output-uuid-unstable-v1.xml"
        "${TREELAND_PROTOCOLS_DATA_DIR}/treeland-output-uuid-head-unstable-v1.xml"
        "${WLR_PROTOCOLS_DATADIR}/unstable/wlr-output-power-management-unstable-v1.xml"
        "${WLR_PROTOCOLS_DATADIR}/unstable/wlr-output-management-unstable-v1.xml"
)

# A pending configuration or a disabled primary must not leak into another case.
set(group_test test_treeland_output_group_manager_v1)
foreach(scenario IN ITEMS pending rollback rollback_after_off primary)
    set(test_name ${group_test}_dpms_${scenario})
    add_test(NAME ${test_name} COMMAND ${group_test})
    foreach(prop IN ITEMS ENVIRONMENT ENVIRONMENT_MODIFICATION LABELS TIMEOUT SKIP_REGULAR_EXPRESSION SKIP_RETURN_CODE)
        get_test_property(${group_test} ${prop} value)
        set_property(TEST ${test_name} PROPERTY ${prop} "${value}")
    endforeach()
    set_property(TEST ${test_name} APPEND PROPERTY ENVIRONMENT "TREELAND_TEST_DPMS=${scenario}")
endforeach()

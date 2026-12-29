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

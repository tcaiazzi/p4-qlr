find_external_library(DEPENDENCY_NAME GMP
                      LIBRARY_NAME gmp)

set(qlr_mtp_libraries)
if(${ENABLE_MTP})
    set(qlr_mtp_libraries ${libmtp})
endif()

build_example(
        NAME qlr-experiment
        SOURCE_FILES qlr-experiment.cc tracer.cc socket-utils.cc utils.cc qlr-utils.cc workload_parser.cc
        LIBRARIES_TO_LINK
        ${libpoint-to-point}
        ${libinternet}
        ${libapplications}
        ${libp4-switch}
        ${libflow-monitor}
        ${qlr_mtp_libraries}
        ${GMP_LIBRARIES}
)

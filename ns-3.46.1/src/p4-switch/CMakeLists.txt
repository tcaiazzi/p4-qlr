find_external_library(DEPENDENCY_NAME BMv2
                      LIBRARY_NAME bmall)

if(${BMv2_FOUND})
    build_lib(
        LIBNAME p4-switch
        SOURCE_FILES
            helper/p4-switch-helper.cc
            model/p4-switch-channel.cc
            model/p4-switch-net-device.cc
            model/p4-pipeline.cc
            model/primitives.cc
            model/switch-mmu.cc
        HEADER_FILES
            helper/p4-switch-helper.h
            model/register_access.h
            model/p4-switch-channel.h
            model/p4-switch-net-device.h
            model/p4-packet-deparser.h
            model/p4-pipeline.h
            model/switch-mmu.h
        LIBRARIES_TO_LINK
            ${libpoint-to-point}
            ${libnetwork}
            ${libcore}
            ${BMv2_LIBRARIES}
    )

    # bmv2's bundled spdlog does not compile as C++20: use a patched copy of it
    find_path(BMv2_SPDLOG_INCLUDE_DIR NAMES bm/spdlog/details/registry.h)
    if(BMv2_SPDLOG_INCLUDE_DIR)
        file(READ ${BMv2_SPDLOG_INCLUDE_DIR}/bm/spdlog/details/registry.h registry_h)
        if("${registry_h}" MATCHES "registry_t<Mutex>\\(")
            set(bmv2_compat_dir ${CMAKE_CURRENT_BINARY_DIR}/bmv2-compat)
            file(COPY ${BMv2_SPDLOG_INCLUDE_DIR}/bm/spdlog DESTINATION ${bmv2_compat_dir}/bm)
            string(REPLACE "registry_t<Mutex>()" "registry_t()" registry_h "${registry_h}")
            string(REPLACE "registry_t<Mutex>(const registry_t<Mutex>&)"
                           "registry_t(const registry_t<Mutex>&)" registry_h "${registry_h}"
            )
            file(WRITE ${bmv2_compat_dir}/bm/spdlog/details/registry.h "${registry_h}")
            target_include_directories(p4-switch BEFORE PUBLIC $<BUILD_INTERFACE:${bmv2_compat_dir}>)
            message(STATUS "p4-switch: using bmv2's spdlog fixed for C++20 from ${bmv2_compat_dir}")
        endif()
    endif()
endif()

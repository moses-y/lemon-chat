# Prepare one server target. Only its intermediate directory may be cleaned.
cmake_minimum_required(VERSION 3.15)

if(NOT TARGET_NAME MATCHES "^(windows|linux|macos)-[a-z0-9_]+$")
    message(FATAL_ERROR "Invalid server target: ${TARGET_NAME}")
endif()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/.." REALPATH)
set(source "${root}/server-source-code/main-server/third-party")
set(work "${root}/buildresult/intermediate/server/${TARGET_NAME}")
set(package "${root}/buildresult/server/${TARGET_NAME}")
get_filename_component(real_work "${work}" REALPATH)
if(NOT real_work STREQUAL work)
    message(FATAL_ERROR "Unexpected server build path: ${real_work}")
endif()
if(CLEAN_BUILD)
    # refuse to clear a server data directory
    file(GLOB server_data "${work}/server_settings.json*" "${work}/music-bots-*.bin*")
    if(work STREQUAL package OR server_data)
        message(FATAL_ERROR "Refusing to clean a server folder or its data: ${work}")
    endif()
    file(REMOVE_RECURSE "${work}")
endif()
set(deps "${work}/dependencies")
file(MAKE_DIRECTORY "${work}/libraries" "${package}")

# LibTomCrypt runs make beside its sources and reads the adjacent LibTomMath headers.
file(COPY "${source}/libtom/libtomcrypt" DESTINATION "${deps}/libtom"
    PATTERN "CMakeFiles" EXCLUDE PATTERN "*.o" EXCLUDE PATTERN "*.a" EXCLUDE
    PATTERN "*.exe" EXCLUDE PATTERN "*.dll" EXCLUDE PATTERN "*.obj" EXCLUDE)
file(COPY "${source}/libtom/libtommath/" DESTINATION "${deps}/libtom/libtommath"
    FILES_MATCHING PATTERN "*.h" PATTERN "CMakeFiles" EXCLUDE)

# stunnel also builds in place. Keep its OpenSSL cache with this target.
if(BUILD_STUNNEL AND EXISTS "${source}/stunnel")
    file(COPY "${source}/stunnel" DESTINATION "${deps}"
        PATTERN "win-build" EXCLUDE PATTERN "openssl" EXCLUDE
        PATTERN "obj" EXCLUDE PATTERN ".deps" EXCLUDE PATTERN ".libs" EXCLUDE
        PATTERN "config.status" EXCLUDE PATTERN "config.cache" EXCLUDE
        PATTERN "*.exe" EXCLUDE PATTERN "*.dll" EXCLUDE PATTERN "*.o" EXCLUDE
        PATTERN "*.a" EXCLUDE PATTERN "*.obj" EXCLUDE PATTERN "*.log" EXCLUDE
        PATTERN "src/stunnel" EXCLUDE PATTERN "stunnel.conf" EXCLUDE)
endif()

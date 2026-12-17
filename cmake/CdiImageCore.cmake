# Pinned RetroPortingToolKit/recomp-image-core: disc-image container reading
# (CUE/BIN, CHD, raw BIN) for both the disc recompiler and the player. CD-i
# filesystem interpretation stays in common/disc_parser.c on top of it.
if(NOT TARGET recomp_image_core)
    set(CDI_IMAGE_CORE_DIR "${CMAKE_CURRENT_LIST_DIR}/../external/shared-cores/recomp-image-core")
    if(NOT EXISTS "${CDI_IMAGE_CORE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Initialize the pinned image core: git submodule update --init --recursive")
    endif()
    set(_cdi_image_saved_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF)
    add_subdirectory("${CDI_IMAGE_CORE_DIR}" "${CMAKE_BINARY_DIR}/shared-image" EXCLUDE_FROM_ALL)
    set(BUILD_TESTING "${_cdi_image_saved_testing}")
endif()

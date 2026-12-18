if(NOT DEFINED OIDN_ROOT)
  if(WIN32)
    set(OIDN_ROOT "C:/Windows/bin/oidn-2.4.1")
  elseif(APPLE)
    set(OIDN_ROOT "/opt/homebrew/Cellar/open-image-denoise")
    file(GLOB OIDN_VERSIONED_DIRS "${OIDN_ROOT}/*")
    if(OIDN_VERSIONED_DIRS)
      list(GET OIDN_VERSIONED_DIRS 0 OIDN_ROOT) # Take the first match
    endif()
  else()
    set(OIDN_ROOT "/opt/oidn-2.3.3.x86_64.linux")
  endif()
endif()

message("Looking at OIDN_ROOT ${OIDN_ROOT}")

# find_path/find_library cache their result: drop it when OIDN_ROOT points elsewhere, so a
# reconfigure with another OIDN version does not keep the old headers and library.
if(NOT "${OIDN_ROOT}" STREQUAL "${OpenImageDenoise_ROOT_USED}")
  unset(OpenImageDenoise_INCLUDE_DIR CACHE)
  unset(OpenImageDenoise_LIBRARY CACHE)
  set(OpenImageDenoise_ROOT_USED "${OIDN_ROOT}" CACHE INTERNAL "OIDN_ROOT of the cached OIDN paths")
endif()

find_path(
  OpenImageDenoise_INCLUDE_DIR
  NAMES OpenImageDenoise/oidn.hpp
  PATHS ${OIDN_ROOT}/include/
  NO_DEFAULT_PATH
)

if(OpenImageDenoise_INCLUDE_DIR)
  include_directories(${OpenImageDenoise_INCLUDE_DIR})
endif()

find_library(
  OpenImageDenoise_LIBRARY
  NAMES OpenImageDenoise
  PATHS ${OIDN_ROOT}/lib
  NO_DEFAULT_PATH
)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(OpenImageDenoise
  FOUND_VAR
    OpenImageDenoise_FOUND
  REQUIRED_VARS
    OIDN_ROOT
    OpenImageDenoise_INCLUDE_DIR
    OpenImageDenoise_LIBRARY
)

if(OpenImageDenoise_FOUND AND NOT TARGET OpenImageDenoise::OpenImageDenoise)
    add_library(OpenImageDenoise::OpenImageDenoise UNKNOWN IMPORTED)
    set_target_properties(OpenImageDenoise::OpenImageDenoise PROPERTIES
        IMPORTED_LOCATION "${OpenImageDenoise_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${OpenImageDenoise_INCLUDE_DIR}")
endif()
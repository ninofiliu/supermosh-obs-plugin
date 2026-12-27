# CMake Windows defaults module

include_guard(GLOBAL)

# Enable find_package targets to become globally available targets
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL TRUE)

include(buildspec)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  # ALLUSERSPROFILE uses backslashes (e.g. "C:\ProgramData"); convert it to a
  # forward-slash CMake path before appending to it, otherwise the resulting
  # mixed-separator string breaks parsing of the generated cmake_install.cmake.
  cmake_path(CONVERT "$ENV{ALLUSERSPROFILE}" TO_CMAKE_PATH_LIST _allusersprofile_path)
  set(
    CMAKE_INSTALL_PREFIX
    "${_allusersprofile_path}/obs-studio/plugins"
    CACHE STRING
    "Default plugin installation directory"
    FORCE
  )
  unset(_allusersprofile_path)
endif()

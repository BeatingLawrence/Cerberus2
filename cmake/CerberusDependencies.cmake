function(cerberus_link_postgresql target)
  if(NOT POSTGRESQL)
    return()
  endif()

  find_library(PQXX_LIBRARY NAMES pqxx libpqxx)

  if(NOT PQXX_LIBRARY)
    message(FATAL_ERROR "pqxx library not found")
  endif()

  target_link_libraries(${target} PRIVATE ${PQXX_LIBRARY})
  target_compile_definitions(${target} PRIVATE POSTGRESQL_SUPPORT)
endfunction()

function(cerberus_link_boost_regex target)
  if(CERBERUS_BOOST_REGEX_STATIC)
    if(NOT CERBERUS_BOOST_ROOT)
      message(FATAL_ERROR
        "CERBERUS_BOOST_REGEX_STATIC is ON, but CERBERUS_BOOST_ROOT is empty. "
        "Set CERBERUS_BOOST_ROOT to either a Boost source root containing boost/regex.hpp "
        "and libs/regex/src/*.cpp, a Boost.Regex module root containing include/boost/regex.hpp "
        "and src/*.cpp, or set CERBERUS_BOOST_REGEX_STATIC=OFF "
        "to link the external libboost_regex.so runtime dependency."
      )
    endif()

    get_filename_component(CERBERUS_BOOST_ROOT_ABS "${CERBERUS_BOOST_ROOT}" ABSOLUTE)

    if(EXISTS "${CERBERUS_BOOST_ROOT_ABS}/include/boost/regex.hpp")
      set(CERBERUS_BOOST_REGEX_INCLUDE_DIR "${CERBERUS_BOOST_ROOT_ABS}/include")
    elseif(EXISTS "${CERBERUS_BOOST_ROOT_ABS}/boost/regex.hpp")
      set(CERBERUS_BOOST_REGEX_INCLUDE_DIR "${CERBERUS_BOOST_ROOT_ABS}")
    else()
      message(FATAL_ERROR
        "CERBERUS_BOOST_ROOT is set to '${CERBERUS_BOOST_ROOT_ABS}', but neither "
        "include/boost/regex.hpp nor boost/regex.hpp was found"
      )
    endif()

    if(EXISTS "${CERBERUS_BOOST_ROOT_ABS}/src")
      set(CERBERUS_BOOST_REGEX_SRC_DIR "${CERBERUS_BOOST_ROOT_ABS}/src")
    elseif(EXISTS "${CERBERUS_BOOST_ROOT_ABS}/libs/regex/src")
      set(CERBERUS_BOOST_REGEX_SRC_DIR "${CERBERUS_BOOST_ROOT_ABS}/libs/regex/src")
    else()
      message(FATAL_ERROR
        "CERBERUS_BOOST_REGEX_STATIC requires Boost.Regex sources, but neither "
        "'${CERBERUS_BOOST_ROOT_ABS}/src' nor '${CERBERUS_BOOST_ROOT_ABS}/libs/regex/src' was found"
      )
    endif()

    if(NOT EXISTS "${CERBERUS_BOOST_REGEX_SRC_DIR}")
      message(FATAL_ERROR
        "CERBERUS_BOOST_REGEX_STATIC requires Boost.Regex sources, but '${CERBERUS_BOOST_REGEX_SRC_DIR}' was not found"
      )
    endif()

    file(GLOB CERBERUS_BOOST_REGEX_SOURCES CONFIGURE_DEPENDS
      "${CERBERUS_BOOST_REGEX_SRC_DIR}/*.cpp"
    )
    if(NOT CERBERUS_BOOST_REGEX_SOURCES)
      message(FATAL_ERROR
        "CERBERUS_BOOST_REGEX_STATIC requires Boost.Regex .cpp sources, but none were found in '${CERBERUS_BOOST_REGEX_SRC_DIR}'"
      )
    endif()

    message(STATUS "Using static Boost.Regex from module root: ${CERBERUS_BOOST_ROOT_ABS}")
    message(STATUS "Using Boost.Regex include root: ${CERBERUS_BOOST_REGEX_INCLUDE_DIR}")

    unset(Boost_DIR CACHE)
    unset(Boost_INCLUDE_DIR CACHE)
    unset(Boost_REGEX_LIBRARY_DEBUG CACHE)
    unset(Boost_REGEX_LIBRARY_RELEASE CACHE)
    unset(boost_regex_DIR CACHE)

    add_library(cerberus_boost_regex_static STATIC ${CERBERUS_BOOST_REGEX_SOURCES})
    target_include_directories(cerberus_boost_regex_static PUBLIC "${CERBERUS_BOOST_REGEX_INCLUDE_DIR}")
    target_compile_definitions(cerberus_boost_regex_static PUBLIC BOOST_REGEX_STANDALONE)
    if(MSVC)
      target_compile_definitions(cerberus_boost_regex_static PRIVATE _CRT_SECURE_NO_WARNINGS)
      target_compile_options(cerberus_boost_regex_static PRIVATE /wd4267)
    endif()
    if(NOT MSVC)
      message(STATUS "Building static Boost.Regex with position independent code")
      set_target_properties(cerberus_boost_regex_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()

    target_include_directories(${target} PUBLIC "${CERBERUS_BOOST_REGEX_INCLUDE_DIR}")
    target_link_libraries(${target} PUBLIC cerberus_boost_regex_static)
    return()
  endif()

  message(STATUS "Using external dynamic Boost.Regex runtime dependency")

  if(POLICY CMP0167)
    cmake_policy(PUSH)
    cmake_policy(SET CMP0167 OLD)
  endif()

  set(Boost_USE_STATIC_LIBS OFF)
  find_package(Boost QUIET COMPONENTS regex)

  if(POLICY CMP0167)
    cmake_policy(POP)
  endif()

  if(NOT Boost_FOUND)
    message(FATAL_ERROR
      "Dynamic Boost.Regex was not found. Install Boost.Regex for this toolchain, "
      "or set CERBERUS_BOOST_REGEX_STATIC=ON and CERBERUS_BOOST_ROOT to Boost sources."
    )
  endif()

  if(TARGET Boost::regex)
    target_link_libraries(${target} PUBLIC Boost::regex)
  else()
    target_include_directories(${target} PUBLIC ${Boost_INCLUDE_DIRS})
    target_link_libraries(${target} PUBLIC ${Boost_REGEX_LIBRARY})
  endif()
endfunction()

cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
option(ENABLE_QT "Use Qt functionality" ON)
option(ENABLE_BUILD_LEGACY "Enable legacy build" ON)

include(compilerconfig)
include(defaults)
include(helpers)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Third-party (static, linked into the plugin):
# lunasvg (SVG rasterizer), pugixml (SVG DOM preprocessing / animation extraction), libwebp (animated WebP)
include(FetchContent)
set(BUILD_SHARED_LIBS OFF)
set(LUNASVG_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(PLUTOVG_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(PUGIXML_INSTALL OFF CACHE BOOL "" FORCE)
foreach(
  _opt
  IN
  ITEMS ANIM_UTILS CWEBP DWEBP GIF2WEBP IMG2WEBP VWEBP WEBPINFO LIBWEBPMUX WEBPMUX EXTRAS
)
  set(WEBP_BUILD_${_opt} OFF CACHE BOOL "" FORCE)
endforeach()
FetchContent_Declare(
  lunasvg
  GIT_REPOSITORY https://github.com/sammycage/lunasvg.git
  GIT_TAG v3.5.0
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL
)
FetchContent_Declare(
  pugixml
  GIT_REPOSITORY https://github.com/zeux/pugixml.git
  GIT_TAG v1.15
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL
)
FetchContent_Declare(
  libwebp
  GIT_REPOSITORY https://github.com/webmproject/libwebp.git
  GIT_TAG v1.6.0
  GIT_SHALLOW TRUE
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(lunasvg pugixml libwebp)
foreach(
  _dep
  IN
  ITEMS
    lunasvg
    plutovg
    pugixml-static
    webp
    webpdemux
    webpdecode
    webpdspdecode
    webputilsdecode
    webpdsp
    webputils
    sharpyuv
)
  if(TARGET ${_dep})
    set_target_properties(${_dep} PROPERTIES COMPILE_WARNING_AS_ERROR OFF)
    target_compile_options(${_dep} PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
  endif()
endforeach()

# FFmpeg (bundled with obs-deps on Windows/macOS, distro packages on Linux)
set(_ffmpeg_libs avformat avcodec avutil swscale)
find_path(FFMPEG_INCLUDE_DIR libavformat/avformat.h REQUIRED)
foreach(_lib IN LISTS _ffmpeg_libs)
  find_library(FFMPEG_${_lib}_LIBRARY NAMES ${_lib} REQUIRED)
  list(APPEND FFMPEG_LIBRARIES ${FFMPEG_${_lib}_LIBRARY})
endforeach()

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(
  ${CMAKE_PROJECT_NAME}
  PRIVATE OBS::libobs lunasvg::lunasvg pugixml::static webpdemux ${FFMPEG_LIBRARIES}
)
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${FFMPEG_INCLUDE_DIR} ${libwebp_SOURCE_DIR}/src src)
# MSVC: numeric narrowing in pixel/geometry math is intentional
target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/wd4244 /wd4267 /wd4305>)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

if(ENABLE_QT)
  find_package(Qt6 REQUIRED COMPONENTS Widgets Core)
  # Qt still links the AGL framework, which the macOS 26 SDK no longer ships
  if(APPLE AND TARGET WrapOpenGL::WrapOpenGL)
    get_target_property(_gl_libs WrapOpenGL::WrapOpenGL INTERFACE_LINK_LIBRARIES)
    list(FILTER _gl_libs EXCLUDE REGEX "AGL")
    set_target_properties(WrapOpenGL::WrapOpenGL PROPERTIES INTERFACE_LINK_LIBRARIES "${_gl_libs}")
  endif()
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Widgets)
  # No Q_OBJECT classes: skip moc (its compiler probe breaks on recent Xcode toolchains)
endif()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/plugin-main.cpp
    src/common.cpp
    src/color.cpp
    src/image-source.cpp
    src/svg/animation.cpp
    src/svg/model.cpp
    src/svg/presets.cpp
    src/svg-sources.cpp
    src/editor.cpp
)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

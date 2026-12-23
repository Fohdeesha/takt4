# Checks that the Skia libraries in the build are the ones takt4 was checked against.
#
# Slint draws with Skia, and rust-skia's build script downloads Skia prebuilt, over HTTPS but
# with no checksum of its own. So the archive it unpacked is compared, library by library,
# with the sha256 recorded here, and a difference fails. Run as a test (tests/CMakeLists.txt),
# because the archive only exists once cargo has built Slint, and globbing the build tree on
# every build would slow every build.
#
# Every platform takt4 is released for has its own archive, and its own hashes below: Windows x64,
# Linux x64 and both kinds of Mac. It was Windows alone until the other two had been released for
# two months with nothing looking at what they drew with. When skia-bindings moves, record all four
# archives' hashes here in the same commit (they are attached to the release of that version at
# github.com/rust-skia/skia-binaries, one archive per key).
#
#   cmake -DROOT=<build tree> -DPLATFORM=<windows-x64|linux-x64|macos-x64|macos-arm64> \
#         -P cmake/check_skia.cmake

# skia-bindings 0.153.3, which Slint 1.18.1 uses: Windows recorded 2026-09-24, the others
# 2026-12-23. No textlayout since Slint 1.18, so an archive holds two libraries where 0.99.0's held
# six. What comes after the platform in a key is the features Slint asks for there: Direct3D and
# OpenGL on Windows, Metal on a Mac, OpenGL and Vulkan on Linux.
set(expected_tag "0.153.3")
set(commit "b7f043e0b1e2a850e702")
if(PLATFORM STREQUAL "windows-x64")
  set(expected_key "${commit}-x86_64-pc-windows-msvc-d3d-ganesh-gl-jpegd-jpege-pdf")
  set(expected_hashes
    "skia-bindings.lib=d1aed821c5e83e7b658ea1cea7cd90f50bd367abf5253d11b3d25bcc2752da13"
    "skia.lib=639cdebf3f049e2f1aa615746c1e99c04bc8914c80fe29e6ea2a0480c37bb75d")
elseif(PLATFORM STREQUAL "linux-x64")
  set(expected_key "${commit}-x86_64-unknown-linux-gnu-ganesh-gl-jpegd-jpege-pdf-vulkan")
  set(expected_hashes
    "libskia-bindings.a=9aa46d03d11b5fa92dbb1edbd4f9584045f138f0ada15b8eaef09d8af91e37ee"
    "libskia.a=3b6b533dccaf1daa1e9dbb52ce9e0d783df746e8b645c9c359df586f53b0dbac")
elseif(PLATFORM STREQUAL "macos-x64")
  set(expected_key "${commit}-x86_64-apple-darwin-ganesh-gl-jpegd-jpege-metal-pdf")
  set(expected_hashes
    "libskia-bindings.a=555aea0db34a10747377a17d365866e696404249550e313d75d6be789f904a2b"
    "libskia.a=4123703f440d93aba8ea43390dc4eb5c9bda57f06b574ed2fc1df76f5516d1ba")
elseif(PLATFORM STREQUAL "macos-arm64")
  set(expected_key "${commit}-aarch64-apple-darwin-ganesh-gl-jpegd-jpege-metal-pdf")
  set(expected_hashes
    "libskia-bindings.a=bed7f1fea66691845c1e2b117bdb4ae278a8ad99acb1dfd2af5f7eef93223470"
    "libskia.a=ef941d0b58c7c42b8ebedf260f756c4b819a3595bc79789af3ef3f924d837cdc")
else()
  message(FATAL_ERROR "no Skia hashes are recorded for the platform '${PLATFORM}'")
endif()

file(GLOB_RECURSE keys "${ROOT}/key.txt")
set(checked 0)
set(stale "")
foreach(key_file IN LISTS keys)
  get_filename_component(dir "${key_file}" DIRECTORY)
  if(NOT dir MATCHES "skia-bindings-[0-9a-f]+/out/skia$")
    continue()
  endif()
  file(READ "${key_file}" key)
  string(STRIP "${key}" key)
  file(READ "${dir}/tag.txt" tag)
  string(STRIP "${tag}" tag)
  # Another version's copy is what cargo left behind from before a bump: it keeps every build
  # script's output directory, and nothing links the old ones. Said, and not checked. A bump
  # with no hashes recorded still fails below, because then no copy is the version expected.
  if(NOT key STREQUAL expected_key OR NOT tag STREQUAL expected_tag)
    list(APPEND stale "${tag}")
    continue()
  endif()
  foreach(pair IN LISTS expected_hashes)
    string(REPLACE "=" ";" parts "${pair}")
    list(GET parts 0 name)
    list(GET parts 1 want)
    file(SHA256 "${dir}/${name}" have)
    if(NOT "${have}" STREQUAL "${want}")
      message(FATAL_ERROR "${dir}/${name} has sha256 ${have}, but ${want} is what was checked")
    endif()
  endforeach()
  math(EXPR checked "${checked} + 1")
endforeach()

if(checked EQUAL 0)
  set(only "")
  if(stale)
    set(only " (only leftovers of skia-bindings ${stale})")
  endif()
  message(FATAL_ERROR "no unpacked Skia archive ${expected_tag} ${expected_key} under ${ROOT}"
                      "${only}: has Slint been built, or has skia-bindings moved without its "
                      "hashes being recorded here?")
endif()
if(stale)
  list(REMOVE_DUPLICATES stale)
  message(STATUS "left alone: cargo's leftover unpacked archive(s) of skia-bindings ${stale}")
endif()
message(STATUS "Skia prebuilt ${expected_tag} ${expected_key}: ${checked} unpacked cop(ies), every library as checked")

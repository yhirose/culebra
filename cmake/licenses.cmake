# What a culebra binary, or a program `culebra build` makes with it, carries
# from elsewhere and whose terms ask for a notice in a binary (code in the
# public domain and the like has no row). Read by CMakeLists.txt, for the files
# the notices depend on, and by gen_licenses.cmake, which embeds them.
#
# name|licence|carried by|only with|file|first words|last words
#   carried by  `core` (every built program), `compiler` (culebra alone), or
#               the first name of a kFeatureAxes row (src/main.cc), `/--flag`
#               after it for an axis built without it under that flag;
#               several between commas
#   only with   what this build has to have for the row to be there, any one
#               of several between commas (empty: always)
#   file        from the top of the tree; misc/licenses/ has the texts of what
#               is linked but not vendored, or vendored without its text. With
#               a `*`, every file it matches that has the first words
#   the words   where the text starts and ends in a source file, they
#               included (empty: the whole file)
set(_culebra_license_rows
  "Culebra|MIT|core||LICENSE||"
  "CORE-MATH|MIT|core||vendor/core-math/LICENSE||"
  "cpp-peglib|MIT|core||vendor/cpp-peglib/LICENSE||"
  "cpp-fstlib|MIT|core||vendor/cpp-fstlib/LICENSE||"
  "cpp-unicodelib|MIT|core||vendor/cpp-unicodelib/LICENSE||"
  "Unicode character data|Unicode-3.0|core||misc/licenses/unicode.txt||"
  "MinGW-w64 runtime|various|core|WIN32|misc/licenses/mingw-w64.txt||"
  "winpthreads|MIT and BSD-3-Clause|core|WIN32|misc/licenses/winpthreads.txt||"
  "cpp-regexlib|MIT|Regex||vendor/cpp-regexlib/LICENSE||"
  "cpp-searchlib|MIT|Search,segmenter||vendor/cpp-searchlib/LICENSE||"
  "cpp-vmlib|MIT|CodeGen,spawn_source||vendor/cpp-vmlib/LICENSE||"
  "cpp-tensorlib|MIT|core||vendor/cpp-tensorlib/LICENSE||"
  "cpp-httplib|MIT|Http|HTTP|vendor/cpp-httplib/LICENSE||"
  "OpenSSL|Apache-2.0|Http/--no-tls|HTTP|misc/licenses/openssl.txt||"
  "zlib|Zlib|Http,Compress|WIN32|misc/licenses/zlib.txt||"
  "cpp-zipper|MIT|Compress|ZIP|vendor/cpp-zipper/LICENSE||"
  "MiniZip|Zlib|Compress|ZIP|vendor/minizip/minizip/unzip.h|Condition of use|source distribution."
  "Info-ZIP|Info-ZIP|Compress|ZIP|vendor/minizip/LICENSE.Info-Zip||"
  "SDL|Zlib|Scene,Canvas|WINDOW|vendor/SDL/LICENSE.txt||"
  "HIDAPI|HIDAPI|Scene,Canvas|WINDOW|vendor/SDL/src/hidapi/LICENSE-orig.txt||"
  "yuv2rgb|BSD-3-Clause|Scene,Canvas|WINDOW|vendor/SDL/src/video/yuv2rgb/LICENSE||"
  "imKStoUCS|MIT|Scene,Canvas|WINDOW_LINUX|vendor/SDL/src/events/imKStoUCS.c|Copyright (C) 2003|DEALINGS IN THE SOFTWARE."
  "edid-parse|MIT|Scene,Canvas|WINDOW_LINUX|vendor/SDL/src/video/x11/edid-parse.c|Copyright 2007|DEALINGS IN THE SOFTWARE."
  "xsettings-client|HPND|Scene,Canvas|WINDOW_LINUX|vendor/SDL/src/video/x11/xsettings-client.c|Copyright © 2001|PERFORMANCE OF THIS SOFTWARE."
  "xdg-user-dir-lookup|MIT|Scene,Canvas|WINDOW_LINUX|vendor/SDL/src/filesystem/unix/SDL_sysfilesystem.c|Copyright (c) 2007 Red Hat|  SOFTWARE."
  "Wayland protocols|MIT and HPND|Scene,Canvas|WINDOW_LINUX|vendor/SDL/wayland-protocols/*.xml|<copyright>|</copyright>"
  "raylib|Zlib|Scene,Canvas,Audio|WINDOW,AUDIO|vendor/raylib/LICENSE||"
  "Khronos headers|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/glad.h|Copyright (c) 2008-2018 The Khronos|DEALINGS IN THE MATERIALS."
  "qoi|MIT|Scene,Canvas|WINDOW|misc/licenses/qoi.txt||"
  "par_shapes|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/par_shapes.h|Copyright (c) 2019|// SOFTWARE."
  "cgltf|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/cgltf.h|Copyright (c) 2018-2021|* SOFTWARE."
  "jsmn|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/cgltf.h|Copyright (c) 2010 Serge|* THE SOFTWARE."
  "m3d|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/m3d.h|Copyright (C) 2020 bzt|DEALINGS IN THE SOFTWARE."
  "tinyobjloader-c|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/tinyobj_loader_c.h|Copyright (c) 2016|THE SOFTWARE."
  "vox_loader|MIT|Scene,Canvas|WINDOW|vendor/raylib/src/external/vox_loader.h|Copyright (c) 2021|THE SOFTWARE."
  "cpp-midilib|MIT|Audio|AUDIO|vendor/cpp-midilib/LICENSE||"
  "webview|MIT|Webview|WEBVIEW|vendor/webview/webview.h|Copyright (c) 2017|* SOFTWARE."
  "WASM-4 font|ISC|Canvas||misc/licenses/wasm4.txt||"
  "cpp-llamalib|MIT|Llama|LLAMA|vendor/cpp-llamalib/LICENSE||"
  "llama.cpp|MIT|Llama|LLAMA|misc/licenses/llama.cpp.txt||"
  "llamafile|MIT|Llama|LLAMA|misc/licenses/llamafile.txt||"
  "cpp-linenoise|BSD-2-Clause|compiler||vendor/cpp-linenoise/LICENSE||"
  "LLVM|Apache-2.0 WITH LLVM-exception|compiler|JIT|misc/licenses/llvm.txt||"
  "cpp-embedlib|MIT|compiler||vendor/cpp-embedlib/LICENSE||"
  "Zstandard|BSD-3-Clause|compiler|ZSTD|misc/licenses/zstd.txt||"
  "libxml2|MIT|compiler|LIBXML2|misc/licenses/libxml2.txt||"
  "libiconv|LGPL-2.1-or-later|compiler|LIBXML2|misc/licenses/lgpl-2.1.txt||"
)

# The rows a build that has the words `have` carries, to `rows_var`, and the
# files they read under `root`, to `files_var`.
function(culebra_licenses root have rows_var files_var)
  set(rows "")
  set(files "")
  foreach(row IN LISTS _culebra_license_rows)
    string(REPLACE "|" ";" parts "${row}")
    list(GET parts 3 only)
    list(GET parts 4 file)
    string(REPLACE "," ";" only "${only}")
    set(there TRUE)
    if(only)
      set(there FALSE)
      foreach(word IN LISTS only)
        if(word IN_LIST have)
          set(there TRUE)
        endif()
      endforeach()
    endif()
    if(there)
      list(APPEND rows "${row}")
      if(file MATCHES "[*]")
        file(GLOB matched "${root}/${file}")
        list(APPEND files ${matched})
      else()
        list(APPEND files "${root}/${file}")
      endif()
    endif()
  endforeach()
  list(REMOVE_DUPLICATES files)
  set(${rows_var} "${rows}" PARENT_SCOPE)
  set(${files_var} "${files}" PARENT_SCOPE)
endfunction()

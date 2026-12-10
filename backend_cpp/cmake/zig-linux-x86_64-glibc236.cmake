# CMake toolchain: Zig (0.17.x, bundled clang 22) cross-compiling for x86_64 Linux against glibc 2.36
# symbol versions (Debian 12 baseline and anything newer).
#
#  * zig provides the glibc 2.36 link stubs + headers, so every referenced GLIBC_x.y symbol is <= 2.36
#    regardless of the build host's glibc;
#  * zig c++ links LLVM libc++ / libc++abi / libunwind statically -> no libstdc++.so / libgcc_s.so at runtime;
#  * host libraries / headers / CMake packages are never searched (hermetic: everything is vendored).
#
# The zig binary is located by the wrapper scripts: $GT_ZIG, then `zig` on PATH, then ~/.local/bin/zig.
# The target triple can be overridden with $GT_ZIG_TARGET (default x86_64-linux-gnu.2.36).

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(_gt_zig_dir "${CMAKE_CURRENT_LIST_DIR}")
set(CMAKE_C_COMPILER   "${_gt_zig_dir}/zig-cc.sh")
set(CMAKE_CXX_COMPILER "${_gt_zig_dir}/zig-cxx.sh")
set(CMAKE_AR     "${_gt_zig_dir}/zig-ar.sh"     CACHE FILEPATH "zig ar (llvm-ar)" FORCE)
set(CMAKE_RANLIB "${_gt_zig_dir}/zig-ranlib.sh" CACHE FILEPATH "zig ranlib (llvm-ranlib)" FORCE)

# zig's linker driver rejects --dependency-file (used by CMake >= 3.27 for Ninja link dependencies).
set(CMAKE_LINK_DEPENDS_USE_LINKER FALSE)

# Code generation / hardening for the deployable binary.
set(CMAKE_C_FLAGS_INIT   "-ffunction-sections -fdata-sections -fstack-protector-strong")
set(CMAKE_CXX_FLAGS_INIT "-ffunction-sections -fdata-sections -fstack-protector-strong")
set(CMAKE_C_FLAGS_RELEASE_INIT   "-O2 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE_INIT "-O2 -DNDEBUG")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-Wl,--gc-sections -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack")
set(CMAKE_EXE_LINKER_FLAGS_RELEASE_INIT "-s")

# Hermetic search: re-root every library/include/package lookup into a directory that does not exist, so a
# stray find_library()/find_path() can never resolve to a host (Ubuntu) library.  Programs (python3, sh)
# still come from the host.
set(CMAKE_FIND_ROOT_PATH "${_gt_zig_dir}/.zig-hermetic-no-sysroot")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

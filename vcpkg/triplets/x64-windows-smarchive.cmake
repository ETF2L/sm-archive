# Copyright 2026 ETF2L Contributors, Dave
#
# Static release libraries for the x64 SourceMod extension on Windows, built
# against the static CRT (/MT) as SourceMod's own binaries are.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

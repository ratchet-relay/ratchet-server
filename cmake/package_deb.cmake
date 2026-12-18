# SPDX-License-Identifier: AGPL-3.0-only

# Initial cache of a .deb build: cmake -C cmake/package_deb.cmake -B <dir>. The layout of the
# image (Dockerfile), with the pid folder under /run, where systemd makes it.
set(RR_PACKAGE ON CACHE BOOL "")
set(CMAKE_BUILD_TYPE Release CACHE STRING "")
set(CMAKE_INSTALL_PREFIX /usr CACHE PATH "")
set(RR_INSTALL_SYSCONFDIR /etc/ratchet CACHE STRING "")
set(RR_INSTALL_DATADIR /var/lib/ratchet CACHE STRING "")
set(RR_INSTALL_LOGDIR /var/log/ratchet CACHE STRING "")
set(RR_INSTALL_RUNDIR /run/ratchet CACHE STRING "")
set(RR_INSTALL_LIBDIR lib CACHE STRING "")
set(RR_INSTALL_EXTDIR lib/ratchet/extensions CACHE STRING "")
set(RR_INSTALL_KEYS OFF CACHE BOOL "")
set(RR_TEST_HOOKS OFF CACHE BOOL "")
set(RR_BUILD_TESTS OFF CACHE BOOL "")

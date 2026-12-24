cmake_minimum_required(VERSION 3.16)
# Keep all three firmware profiles on the same version, including cached builds.
set(PROJECT_VER "v2.4.3" CACHE STRING "QCBY firmware version" FORCE)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(qcby-pppos-probe)

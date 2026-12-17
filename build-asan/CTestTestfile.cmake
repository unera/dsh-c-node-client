# CMake generated Testfile for 
# Source directory: /home/dsh/work/ai/src/c-dshnc
# Build directory: /home/dsh/work/ai/src/c-dshnc/build-asan
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(control "/usr/bin/cmake" "-E" "env" "CDSHNC_BIN=/home/dsh/work/ai/src/c-dshnc/build-asan/c-dshnc" "/home/dsh/.nvm/versions/node/v26.13.1/bin/node" "--test" "/home/dsh/work/ai/src/c-dshnc/tests/")
set_tests_properties(control PROPERTIES  _BACKTRACE_TRIPLES "/home/dsh/work/ai/src/c-dshnc/CMakeLists.txt;80;add_test;/home/dsh/work/ai/src/c-dshnc/CMakeLists.txt;0;")

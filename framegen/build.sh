#!/bin/sh
# Builds the framegen prototype layer (no Vulkan library linked: every call is chained through the loader).
set -eu
cd "$(dirname "$0")"
glslc worker.comp -o worker.spv && xxd -i worker.spv > worker_spv.h
glslc interp.comp -o interp.spv && xxd -i interp.spv > interp_spv.h
g++ -std=c++17 -O2 -fPIC -shared -Wall -Wextra -Wno-missing-field-initializers -o libspirit_offload.so spirit_offload.cpp
g++ -std=c++17 -O2 -Wall -Wextra -Wno-missing-field-initializers -o spirit_offload_worker spirit_offload_worker.cpp -lvulkan
echo built

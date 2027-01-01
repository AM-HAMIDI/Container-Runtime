#!/bin/bash
# Configure and build the project into ./build. Extra arguments go to cmake.
set -e
cd "$(dirname "$0")"

cmake -S . -B build "$@"
cmake --build build --parallel
echo "Built build/ContainerRuntime_C"

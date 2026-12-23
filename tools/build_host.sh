#!/usr/bin/env bash
# Build firmware/host:  tools/build_host.sh [upload|release]   (PORT=/dev/ttyACM0 by default)
exec "$(dirname "${BASH_SOURCE[0]}")/fw_build.sh" host "$@"

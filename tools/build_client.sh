#!/usr/bin/env bash
# Build firmware/client:  tools/build_client.sh [upload]   (PORT=/dev/ttyACM0 by default)
exec "$(dirname "${BASH_SOURCE[0]}")/fw_build.sh" client "$@"

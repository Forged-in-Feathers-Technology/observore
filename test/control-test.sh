#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
cjson="${IDF_PATH:-$HOME/esp/esp-idf}/components/json/cJSON"
if [[ ! -f "$cjson/cJSON.c" ]]; then
    echo 'Set IDF_PATH to run the MQTT control integration tests (uses IDF cJSON).' >&2
    exit 1
fi
out=$(mktemp /tmp/observore-control-test.XXXXXX)
trap 'rm -f "$out"' EXIT
${HOST_CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-sign-compare -g \
    -DOBSERVORE_HOST_TEST -Itest/control-stubs -Imain -I"$cjson" \
    test/test_mqtt_control.c main/observore_command.c "$cjson/cJSON.c" -lm -o "$out"
"$out"

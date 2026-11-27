#!/usr/bin/env bash
# Host unit test for the t2sep AKS ep7 wire format (Plan 34).
# Compiles the real driver builder (../t2sep_aks.h) and checks the golden frame.
set -euo pipefail
cd "$(dirname "$0")"
CC=${CC:-cc}
bin=$(mktemp)
trap 'rm -f "$bin"' EXIT
"$CC" -std=c11 -Wall -Wextra -O2 -o "$bin" t2sep_aks_test.c
"$bin"

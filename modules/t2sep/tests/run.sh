#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Luke Channings <luke@channings.me>
#
# Host unit test for the t2sep AKS ep7 wire format.
# Compiles the real driver builder (../t2sep_aks.h) and checks the golden frame.
set -euo pipefail
cd "$(dirname "$0")"
CC=${CC:-cc}
bin=$(mktemp)
trap 'rm -f "$bin"' EXIT
"$CC" -std=c11 -Wall -Wextra -O2 -o "$bin" t2sep_aks_test.c
"$bin"

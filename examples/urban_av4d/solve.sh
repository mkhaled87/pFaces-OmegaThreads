#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
pfaces -CGH -d 1 -k omega@../../kernel-pack -cfg urban_av4d.cfg -p

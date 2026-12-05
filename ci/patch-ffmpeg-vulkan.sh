#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 OpenShot Studios, LLC
# SPDX-License-Identifier: LGPL-3.0-or-later
# Apply the FFmpeg 7.1 Vulkan readback and H.264 lifetime fixes.
set -euo pipefail
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source_dir=${1:?Specify the FFmpeg source directory}
for fix in "$script_dir/patches/ffmpeg-vulkan-readback.patch" \
           "$script_dir/patches/ffmpeg-vulkan-h264-lifetime.patch"; do
if patch --dry-run --reverse --silent -d "$source_dir" -p1 < "$fix" >/dev/null 2>&1; then
    echo "FFmpeg fix already applied: ${fix##*/}"
else
    patch --forward -d "$source_dir" -p1 < "$fix"
fi
done

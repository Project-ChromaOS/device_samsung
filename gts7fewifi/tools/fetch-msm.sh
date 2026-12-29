#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Export a pinned linux-msm project into an empty build directory.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
cache=${T733_MSM_CACHE:-$root/toolchains/msm-cache}
project=${1:?specify a project or --fetch-only}

fetch() {
    local name=$1 rev=$2 dir=$cache/$1 url=https://github.com/linux-msm/$1.git
    if ! git -C "$dir" cat-file -e "$rev^{commit}" 2>/dev/null; then
        if [[ ${T733_OFFLINE:-0} == 1 ]]; then
            echo "Missing $name at $rev in $cache" >&2
            exit 1
        fi
        git init -q --bare "$dir"
        git -C "$dir" fetch --depth=1 --no-tags "$url" "$rev"
        git -C "$dir" update-ref "refs/pins/$rev" "$rev"
    fi
    [[ $(git -C "$dir" rev-parse --verify "$rev^{commit}") == "$rev" ]]
    if [[ $project != --fetch-only ]]; then
        mkdir "$dest"
        git -C "$dir" archive "$rev" | tar --exclude=.github -xf - -C "$dest"
        echo "$rev"
    fi
}

if [[ $project == --fetch-only ]]; then
    projects=(qrtr rmtfs tqftpserv hexagonrpc)
else
    dest=${2:?specify a new output directory}
    projects=("$project")
fi
for name in "${projects[@]}"; do
    case $name in
        qrtr) fetch "$name" 29e36ae164389580a0f8ea7a7fdb728140ae978d ;;
        rmtfs) fetch "$name" b30a3eb38f9af283f18dbd3c7755653efc52c094 ;;
        tqftpserv) fetch "$name" d46637eb3394177eba8b511353d61a74ba382016 ;;
        hexagonrpc) fetch "$name" 3702396f3ef64a9e56af3aabc4d926f7007dd7ea ;;
        *) echo "Unknown linux-msm project: $name" >&2; exit 2 ;;
    esac
done

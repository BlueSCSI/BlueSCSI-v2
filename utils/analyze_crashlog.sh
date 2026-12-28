#!/usr/bin/env bash

# This script can be used for analyzing a crash report.
# It tries to find a matching binary .elf either locally
# or from github releases.
#
# Usage:
#    utils/analyze_crashlog.sh                    # paste log to console, press ctrl-D to end
#    utils/analyze_crashlog.sh log.txt            # read log from file
#    utils/analyze_crashlog.sh log.txt path       # read log from file and find firmware at path

if [ -z "${1:-}" ]; then
    logfile=$(mktemp /tmp/crashlog-XXXXXXX)
    cat - > "$logfile"
else
    logfile="$1"
fi

repo="${GITHUB_REPOSITORY:-BlueSCSI/BlueSCSI-v2}"

# Find firmware compilation time
fwtime=$(grep 'FW Version' "$logfile" | tail -n 1 | grep -Eo '[A-Z][a-z][a-z][[:space:]]+[0-9]+[[:space:]]+[0-9]+[[:space:]]+[0-9:]+' || true)

if [ -z "$fwtime" ]; then
    echo "No FW Version timestamp found in log."
    exit 1
fi

# Check if the firmware file is available locally
echo "Searching for firmware compiled at $fwtime"
scriptdir=$(dirname -- "${BASH_SOURCE[0]}")
search_dirs=("$scriptdir/..")
if [ -n "${2:-}" ]; then
    search_dirs+=("$2")
fi
fwfile=$(find "${search_dirs[@]}" \( -name 'BlueSCSI_*.elf' -o -name 'firmware.elf' \) -exec grep -Fq "$fwtime" {} \; -print -quit)

# Search GitHub for artifacts uploaded within a few minutes of the compilation time
if [ -z "$fwfile" ]; then
    echo "Searching on GitHub ($repo)"
    enddate=$(date -u "+%Y-%m-%dT%H:%M:%SZ" -d "$fwtime 600 seconds" 2>/dev/null || true)
    if [ -n "$enddate" ]; then
        runid=$(gh api "repos/$repo/actions/artifacts?name=BlueSCSI%20binaries&per_page=100" \
            --jq ".artifacts[] | select(.expired == false and .created_at <= \"$enddate\") | .workflow_run.id" | head -n 1 || true)
    fi
    if [ -n "${runid:-}" ]; then
        tmpdir=$(mktemp -d /tmp/crashlog-XXXXXXX)
        trap 'rm -rf "$tmpdir"' EXIT
        echo "Workflow run: https://github.com/$repo/actions/runs/$runid"
        echo "Downloading artifact to $tmpdir (if permission denied, use 'gh auth' to login)"
        (cd "$tmpdir" && gh run download -R "$repo" "$runid" -n "BlueSCSI binaries") || true
        for z in "$tmpdir"/dev-BlueSCSI_*.zip; do
            [ -f "$z" ] && unzip -qo "$z" '*.elf' -d "$tmpdir/elffiles" || true
        done
        fwfile=$(find "$tmpdir" -name '*.elf' -exec grep -Fq "$fwtime" {} \; -print -quit)
    fi
fi

if [ -z "$fwfile" ]; then
    echo "Did not find firmware built at $fwtime!"
    exit 1
else
    echo "Found firmware at $fwfile"
fi

# Get crash addresses
echo
for addr in $(grep -Eo '[ x][0-9a-fA-F]{8}' "$logfile" | tr -d ' x'); do
    arm-none-eabi-addr2line -Cafsip -e "$fwfile" "$addr" | grep -v '?' || true
done

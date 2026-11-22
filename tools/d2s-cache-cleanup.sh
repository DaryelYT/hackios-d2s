#!/bin/sh
set -eu

MIN_FREE_KB=1048576
TAG=d2s-cache-cleanup

log() {
    if [ -x /usr/bin/logger ]; then
        /usr/bin/logger -t "$TAG" "$1"
    else
        printf '%s\n' "$TAG: $1" >&2
    fi
}

if ! df_output=$(/bin/df -Pk /private/var); then
    log "ERROR: unable to read free space for /private/var"
    exit 1
fi

free_kb=$(printf '%s\n' "$df_output" | /usr/bin/awk 'END { print $4 }')
case "$free_kb" in
    ''|*[!0-9]*)
        log "ERROR: invalid free-space value from df"
        exit 1
        ;;
esac

if [ "$free_kb" -ge "$MIN_FREE_KB" ]; then
    log "skip: ${free_kb} KB free; threshold is ${MIN_FREE_KB} KB"
    exit 0
fi

for cache_dir in \
    /private/var/mobile/Library/Caches \
    /private/var/folders
do
    if [ -L "$cache_dir" ]; then
        log "ERROR: refusing to clean symlink $cache_dir"
        exit 1
    fi
    if [ ! -d "$cache_dir" ]; then
        log "skip: cache directory missing: $cache_dir"
        continue
    fi
    if ! /usr/bin/find "$cache_dir" -mindepth 1 -maxdepth 1 -exec /bin/rm -rf {} +; then
        log "ERROR: failed to clean $cache_dir"
        exit 1
    fi
done

if ! df_output=$(/bin/df -Pk /private/var); then
    log "ERROR: cleanup ran, but unable to verify free space afterward"
    exit 1
fi

free_after_kb=$(printf '%s\n' "$df_output" | /usr/bin/awk 'END { print $4 }')
case "$free_after_kb" in
    ''|*[!0-9]*)
        log "ERROR: cleanup ran, but df returned an invalid free-space value afterward"
        exit 1
        ;;
esac

log "cleaned app and temporary caches; free space changed from ${free_kb} KB to ${free_after_kb} KB"

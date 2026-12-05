#!/usr/bin/env bash
# Reads the optional private release source without executing it. The file is plain
# KEY=VALUE data: only the two keys the launcher build compiles in are accepted, and any
# other line is an error. Never use `source`/`.` on the config itself.

read_private_release_config() {
    local file=${1:-} line key value authority
    local page= api= legacy_page= legacy_api= legacy=0
    [[ -n $file && -f $file ]] || return 0
    while IFS= read -r line || [[ -n $line ]]; do
        line=${line%$'\r'}
        [[ -z $line || $line == \#* ]] && continue
        if [[ $line != *=* ]]; then
            echo "private release config: expected KEY=VALUE in $file" >&2
            return 1
        fi
        key=${line%%=*}
        value=${line#*=}
        local target
        case $key in
            EXMBO_RELEASES_PAGE) target=page ;;
            EXMBO_RELEASES_API) target=api ;;
            # The pre-rename names; the EXMBO_* spelling wins when both are present.
            SANCTUARY_RELEASES_PAGE) target=legacy_page legacy=1 ;;
            SANCTUARY_RELEASES_API) target=legacy_api legacy=1 ;;
            *)
                echo "private release config: key '$key' is not allowed" >&2
                return 1
                ;;
        esac
        if [[ $value == *\"* || $value == *\'* ]]; then
            echo "private release config: quoted values are not allowed for $key; use raw KEY=VALUE" >&2
            return 1
        fi
        if [[ $value != https://* ]]; then
            echo "private release config: $key must start with https://" >&2
            return 1
        fi
        authority=${value#https://}
        authority=${authority%%[/?#]*}
        if [[ -z $authority || $authority == *@* || $authority == *[[:space:]]* ]]; then
            echo "private release config: $key has no valid HTTPS host" >&2
            return 1
        fi
        printf -v "$target" '%s' "$value"
    done < "$file"
    if (( legacy )); then
        echo 'note: SANCTUARY_RELEASES_* in the private release config is deprecated; use EXMBO_RELEASES_*.' >&2
    fi
    [[ -n $page ]] || page=$legacy_page
    [[ -n $api ]] || api=$legacy_api
    if [[ -n $page ]]; then export EXMBO_RELEASES_PAGE=$page; fi
    if [[ -n $api ]]; then export EXMBO_RELEASES_API=$api; fi
}

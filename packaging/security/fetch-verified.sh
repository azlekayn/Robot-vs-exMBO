#!/usr/bin/env bash
# Fetch an HTTPS artifact only when a reviewed SHA-256 is supplied, and fail closed.
#
#   fetch-verified.sh <https-url> <64-hex-sha256> <destination> [label]
#
# No fallback, no "skip verification", no curl|sh. On a missing/invalid digest the URL is not
# fetched at all. On a mismatch the partial file is removed and the destination is untouched.
# This proves integrity against the reviewed lock, not publisher authenticity by itself.
set -euo pipefail

fetch_verified() {
    local url=$1 expected=$2 dest=$3 label=${4:-$url}
    local tmp got max_bytes size
    [[ $url == https://* ]] || {
        echo "fetch-verified: refusing non-HTTPS URL for $label" >&2
        return 2
    }
    [[ $expected =~ ^[0-9a-f]{64}$ ]] || {
        echo "fetch-verified: missing or invalid pinned SHA-256 for $label" >&2
        return 2
    }
    command -v curl >/dev/null 2>&1 || { echo 'fetch-verified: curl is required' >&2; return 1; }
    command -v sha256sum >/dev/null 2>&1 || { echo 'fetch-verified: sha256sum is required' >&2; return 1; }
    command -v head >/dev/null 2>&1 || { echo 'fetch-verified: head is required' >&2; return 1; }
    max_bytes=${FETCH_MAX_BYTES:-1073741824}
    [[ $max_bytes =~ ^[0-9]+$ ]] || { echo "fetch-verified: invalid FETCH_MAX_BYTES for $label" >&2; return 2; }
    mkdir -p "$(dirname -- "$dest")"
    tmp=${dest}.part.$$
    rm -f -- "$tmp"
    # Stream the body through a hard byte cap: --max-filesize only works when curl knows
    # Content-Length, so this also bounds chunked responses.
    if ! curl --proto '=https' --proto-redir '=https' --tlsv1.2 \
            --fail --silent --show-error --location --retry 3 --retry-delay 1 \
            --max-time 600 --max-filesize "$max_bytes" \
            -o - "$url" | head -c $((max_bytes + 1)) > "$tmp"; then
        rm -f -- "$tmp"
        echo "fetch-verified: download failed (or exceeded ${max_bytes} bytes) for $label" >&2
        return 1
    fi
    size=$(wc -c < "$tmp")
    if (( size > max_bytes )); then
        rm -f -- "$tmp"
        echo "fetch-verified: $label exceeds the ${max_bytes}-byte stream cap" >&2
        return 1
    fi
    got=$(sha256sum -- "$tmp" | awk '{print $1}')
    if [[ $got != "$expected" ]]; then
        rm -f -- "$tmp"
        echo "fetch-verified: SHA-256 mismatch for $label" >&2
        echo "  expected $expected" >&2
        echo "  got      $got" >&2
        return 1
    fi
    mv -f -- "$tmp" "$dest"
    chmod 0644 -- "$dest" 2>/dev/null || true
    echo "fetch-verified: $label verified ($expected)"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    if (( $# < 3 || $# > 4 )); then
        echo 'usage: fetch-verified.sh <https-url> <64-hex-sha256> <destination> [label]' >&2
        exit 2
    fi
    fetch_verified "$@"
fi

#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# Adapted from the PCCL CI installer at c6fab1fe8ba458595e12c09da15243c6a9f22a7f.
set -euo pipefail

default_url=https://zone-ci.oss-cn-hangzhou.aliyuncs.com/hpn-sdk/2.1.3/hpnsdk2.1.3-ubuntu2404-202611121836-x86_64.bin
default_sha256=9d8f5fd048c6f345e31538713ddf26471a00f64175b5cb309eb43835ea2ed1ac
url=${HPN_SDK_URL-$default_url}
if [[ -z $url ]]; then
    echo 'HPN SDK source: image-builtin'
    exit 0
fi

expected=${HPN_SDK_SHA256:-}
if [[ $url == "$default_url" ]]; then
    if [[ -n $expected && $expected != "$default_sha256" ]]; then
        echo 'The default HPN SDK digest cannot be overridden' >&2
        exit 1
    fi
    expected=$default_sha256
fi
if [[ ! $expected =~ ^[0-9a-f]{64}$ ]]; then
    echo 'An expected SHA-256 is required for the HPN SDK URL' >&2
    exit 1
fi

python3 -S -B - "$url" <<'PY'
import sys
from urllib.parse import urlsplit

url = sys.argv[1]
try:
    parsed = urlsplit(url)
    valid = (parsed.scheme == "https"
             and parsed.hostname == "zone-ci.oss-cn-hangzhou.aliyuncs.com"
             and parsed.port in (None, 443)
             and parsed.username is None and parsed.password is None
             and parsed.path.endswith(".bin")
             and not any(char.isspace() or ord(char) < 32 or ord(char) == 127 for char in url)
             and not any(char in url for char in "?#@"))
except ValueError:
    valid = False
if not valid:
    raise SystemExit("HPN_SDK_URL must be a credential-free HTTPS .bin URL on "
                     "zone-ci.oss-cn-hangzhou.aliyuncs.com, without a query or fragment")
print(f"HPN SDK URL: {url}")
PY

installer=$(mktemp "${TMPDIR:-/tmp}/hpnsdk.XXXXXX")
trap 'rm -f -- "$installer"' EXIT
if ! wget --quiet --max-redirect=0 --tries=3 --timeout=60 --waitretry=5 -O "$installer" -- "$url"; then
    echo 'HPN SDK download failed' >&2
    exit 1
fi
if [[ ! -s $installer ]]; then
    echo 'HPN SDK installer is empty' >&2
    exit 1
fi
python3 -S -B - "$installer" "$expected" <<'PY'
import hashlib
import hmac
import sys

with open(sys.argv[1], "rb") as stream:
    digest = hashlib.sha256()
    for chunk in iter(lambda: stream.read(1024 * 1024), b""):
        digest.update(chunk)
if not hmac.compare_digest(digest.hexdigest(), sys.argv[2]):
    raise SystemExit("HPN SDK installer SHA-256 mismatch")
PY
bash "$installer" --install --force
echo 'HPN SDK installation completed'

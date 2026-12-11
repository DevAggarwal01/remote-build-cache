#!/usr/bin/env python3
"""Bazel credential-helper protocol: disclose a token only to one TLS authority."""
import json
import os
import pathlib
import sys
from urllib.parse import urlsplit


def main():
    request = json.loads(sys.stdin.read(65536))
    uri = urlsplit(request.get("uri", ""))
    expected = os.environ.get("RBC_AUTHORITY", "")
    if not expected or uri.netloc != expected or uri.scheme not in ("https", "grpcs"):
        print("{}")
        return
    token = pathlib.Path(os.environ["RBC_TOKEN_FILE"]).read_text().strip()
    if not 32 <= len(token) <= 4096 or any(character.isspace() for character in token):
        raise ValueError("invalid role token")
    print(json.dumps({"headers": {"Authorization": ["Bearer " + token]}}))


if __name__ == "__main__":
    main()

"""Redact sensitive CLI arguments, headers, tokens, and logs before persisting validation evidence."""

from __future__ import annotations

import re
from typing import Iterable, Sequence
from urllib.parse import parse_qsl, urlencode, urlsplit, urlunsplit

REDACTED = "[REDACTED]"

_SENSITIVE_HEADERS = frozenset({
    "authorization",
    "proxy-authorization",
    "cookie",
    "set-cookie",
    "x-api-key",
    "x-auth-token",
})

_SENSITIVE_FLAGS = frozenset({
    "-u",
    "--user",
    "--token",
    "--access-token",
    "--bearer",
    "--password",
    "--passwd",
    "--secret",
    "--api-key",
    "--client-secret",
})

_SENSITIVE_QUERY_KEYS = frozenset({
    "access_token",
    "token",
    "api_key",
    "apikey",
    "password",
    "passwd",
    "secret",
    "client_secret",
    "authorization",
})

_BEARER_INLINE_RE = re.compile(r"\b(Bearer)\s+([^\s\"'`]+)", re.IGNORECASE)
_BASIC_INLINE_RE = re.compile(r"\b(Basic)\s+([^\s\"'`]+)", re.IGNORECASE)
_HEADER_LINE_RE = re.compile(
    r"(?im)^((?:authorization|proxy-authorization|cookie|set-cookie|x-api-key|x-auth-token)\s*:\s*)(.+)$"
)
_QUERY_TOKEN_RE = re.compile(
    r"(?i)([?&](?:access_token|token|api_key|apikey|password|passwd|secret|client_secret|authorization)=)([^&#\s\"']+)"
)


def _redact_url_query(value: str) -> str:
    if "?" not in value or "://" not in value:
        return _QUERY_TOKEN_RE.sub(rf"\1{REDACTED}", value)
    parts = urlsplit(value)
    if not parts.query:
        return value
    changed = False
    masked_pairs = []
    for key, val in parse_qsl(parts.query, keep_blank_values=True):
        if key.lower() in _SENSITIVE_QUERY_KEYS:
            masked_pairs.append((key, REDACTED))
            changed = True
        else:
            masked_pairs.append((key, val))
    if not changed:
        return value
    return urlunsplit((parts.scheme, parts.netloc, parts.path, urlencode(masked_pairs), parts.fragment))


def _redact_header_value(header_text: str) -> str:
    if ":" not in header_text:
        return REDACTED
    name, raw_value = header_text.split(":", 1)
    if name.strip().lower() not in _SENSITIVE_HEADERS:
        return redact_inline_secrets(header_text)
    stripped = raw_value.strip()
    lower = stripped.lower()
    if lower.startswith("bearer "):
        return f"{name}: Bearer {REDACTED}"
    if lower.startswith("basic "):
        return f"{name}: Basic {REDACTED}"
    return f"{name}: {REDACTED}"


def redact_inline_secrets(text: str) -> str:
    """Redact inline Bearer/Basic tokens and sensitive URL query values inside a single string."""
    text = _BEARER_INLINE_RE.sub(rf"\1 {REDACTED}", text)
    text = _BASIC_INLINE_RE.sub(rf"\1 {REDACTED}", text)
    text = _redact_url_query(text)
    return text


def redact_command_args(args: Sequence[str]) -> list[str]:
    """Return a sanitized copy of CLI arguments with sensitive headers, tokens, and URLs masked."""
    items = [str(item) for item in args]
    redacted: list[str] = []
    i = 0
    while i < len(items):
        arg = items[i]
        lower = arg.lower()

        if arg in ("-H", "--header"):
            redacted.append(arg)
            if i + 1 < len(items):
                redacted.append(_redact_header_value(items[i + 1]))
                i += 2
                continue
            i += 1
            continue

        if lower.startswith("-h=") or lower.startswith("--header="):
            prefix, header_val = arg.split("=", 1)
            redacted.append(f"{prefix}={_redact_header_value(header_val)}")
            i += 1
            continue

        if lower in _SENSITIVE_FLAGS:
            redacted.append(arg)
            if i + 1 < len(items):
                redacted.append(REDACTED)
                i += 2
                continue
            i += 1
            continue

        if "=" in arg:
            flag, _, _val = arg.partition("=")
            if flag.lower() in _SENSITIVE_FLAGS:
                redacted.append(f"{flag}={REDACTED}")
                i += 1
                continue

        if ":" in arg:
            name, _ = arg.split(":", 1)
            if name.strip().lower() in _SENSITIVE_HEADERS:
                redacted.append(_redact_header_value(arg))
                i += 1
                continue

        redacted.append(redact_inline_secrets(arg))
        i += 1
    return redacted


def redact_log_text(text: str) -> str:
    """Redact sensitive headers, bearer tokens, and query tokens from command stdout/stderr logs."""
    lines = [_HEADER_LINE_RE.sub(lambda m: _redact_header_value(m.group(0)), line) for line in text.splitlines(True)]
    return redact_inline_secrets("".join(lines))


def scan_sensitive_markers(text: str, markers: Iterable[str]) -> list[dict[str, object]]:
    """Count exact occurrences of sensitive test markers in text (used for sink scans)."""
    findings: list[dict[str, object]] = []
    for marker in markers:
        if not marker:
            continue
        count = text.count(marker)
        if count > 0:
            findings.append({"marker": marker, "count": count})
    return findings

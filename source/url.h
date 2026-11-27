/*
 * url.h - RFC 3986-ish URL resolution (no platform dependencies)
 */
#pragma once
#include <stddef.h>

/*
 * Resolve `href` against `base` into `out`.
 * - Strips #fragments, normalises "." / ".." path segments.
 * - Returns 0 and writes "" to `out` for hrefs that are not navigable
 *   (empty, "#frag", javascript:, mailto:, tel:, data:, any non-http(s) scheme).
 * - Returns 1 on success.
 */
int url_resolve(const char *base, const char *href, char *out, size_t out_sz);

#pragma once
// ============================================================
//  json_scan.h - minimal JSON field extraction
// ============================================================
//  Deliberately NOT ArduinoJson.
//
//  A 250ms chunk of 24kHz PCM16 is 12KB raw, so ~16KB of base64.
//  Parsing that with a JSON document means a large allocation on
//  every audio frame, several times a second, for the whole life
//  of a session. On a chip with ~300KB of DRAM that fragments the
//  heap and eventually fails an allocation mid-conversation.
//  That was a real bug, not a theoretical one.
//
//  Instead we scan for the two or three fields we actually need,
//  in place, with no copy and no allocation.
//
//  Assumes the compact, unescaped output the Realtime API really
//  produces. Base64 contains no quotes or backslashes, so this is
//  safe on the hot path. Transcript text may contain escapes, but
//  we only ever print that.
// ============================================================

#include <Arduino.h>

// Find a byte sequence inside a buffer that is not NUL-terminated.
inline const char* jsonMemFind(const char* hay, size_t hayLen,
                               const char* needle, size_t needleLen) {
  if (needleLen == 0 || hayLen < needleLen) return nullptr;
  const char* end = hay + hayLen - needleLen;
  for (const char* p = hay; p <= end; ++p) {
    if (memcmp(p, needle, needleLen) == 0) return p;
  }
  return nullptr;
}

// Locate "key":"value" and return a pointer/length INTO the original
// buffer. No copy is made, so the result is only valid while the
// payload is.
inline bool jsonFindString(const char* buf, size_t len, const char* key,
                           const char** valStart, size_t* valLen) {
  char pattern[48];
  int n = snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
  if (n <= 0 || (size_t)n >= sizeof(pattern)) return false;

  const char* p = jsonMemFind(buf, len, pattern, (size_t)n);
  if (!p) return false;

  const char* v = p + n;
  const char* limit = buf + len;
  const char* q = v;
  while (q < limit && *q != '"') {
    if (*q == '\\' && (q + 1) < limit) q += 2;
    else ++q;
  }
  if (q >= limit) return false;   // unterminated - malformed frame

  *valStart = v;
  *valLen = (size_t)(q - v);
  return true;
}

// Compare an extracted span against a literal.
inline bool jsonSpanIs(const char* span, size_t spanLen, const char* expected) {
  size_t n = strlen(expected);
  return spanLen == n && memcmp(span, expected, n) == 0;
}

// Does the payload contain this literal anywhere? Used to spot a
// function_call inside response.done without parsing the output array.
inline bool jsonContains(const char* buf, size_t len, const char* literal) {
  return jsonMemFind(buf, len, literal, strlen(literal)) != nullptr;
}

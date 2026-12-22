// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#ifndef MAC_LANGUAGE_H_
#define MAC_LANGUAGE_H_

#include <cstdint>

// The three letters of ISO 639-2 (terminology code, lower case) for a Macintosh language code of a QuickTime file.
// An empty string for a code that stands for no language. Never null; the text stays valid.
const char* macLanguageLetters(uint32_t code) noexcept;

#endif  // MAC_LANGUAGE_H_

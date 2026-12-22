// Copyright 2026 teaching-droid (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.

#include "macLanguage.h"

#include <algorithm>
#include <iterator>

namespace
{
struct MacLanguage
{
    uint32_t code;
    char letters[4];
};

// In the order of the codes. The comments give the names of the language codes list.
constexpr MacLanguage LANGUAGES[] = {
    {0, "eng"},    // English
    {1, "fra"},    // French
    {2, "deu"},    // German
    {3, "ita"},    // Italian
    {4, "nld"},    // Dutch
    {5, "swe"},    // Swedish
    {6, "spa"},    // Spanish
    {7, "dan"},    // Danish
    {8, "por"},    // Portuguese
    {9, "nor"},    // Norwegian
    {10, "heb"},   // Hebrew
    {11, "jpn"},   // Japanese
    {12, "ara"},   // Arabic
    {13, "fin"},   // Finnish
    {14, "ell"},   // Greek
    {15, "isl"},   // Icelandic
    {16, "mlt"},   // Maltese
    {17, "tur"},   // Turkish
    {18, "hrv"},   // Croatian
    {19, "zho"},   // Traditional Chinese
    {20, "urd"},   // Urdu
    {21, "hin"},   // Hindi
    {22, "tha"},   // Thai
    {23, "kor"},   // Korean
    {24, "lit"},   // Lithuanian
    {25, "pol"},   // Polish
    {26, "hun"},   // Hungarian
    {27, "est"},   // Estonian
    {28, "lav"},   // Lettish, Latvian
    {29, "smi"},   // Saami, Sami
    {30, "fao"},   // Faroese
    {31, "fas"},   // Farsi
    {32, "rus"},   // Russian
    {33, "zho"},   // Simplified Chinese
    {34, "nld"},   // Flemish
    {35, "gle"},   // Irish
    {36, "sqi"},   // Albanian
    {37, "ron"},   // Romanian
    {38, "ces"},   // Czech
    {39, "slk"},   // Slovak
    {40, "slv"},   // Slovenian
    {41, "yid"},   // Yiddish
    {42, "srp"},   // Serbian
    {43, "mkd"},   // Macedonian
    {44, "bul"},   // Bulgarian
    {45, "ukr"},   // Ukrainian
    {46, "bel"},   // Belarusian
    {47, "uzb"},   // Uzbek
    {48, "kaz"},   // Kazakh
    {49, "aze"},   // Azerbaijani
    {50, "aze"},   // AzerbaijanAr
    {51, "hye"},   // Armenian
    {52, "kat"},   // Georgian
    {53, "ron"},   // Moldavian
    {54, "kir"},   // Kirghiz
    {55, "tgk"},   // Tajiki
    {56, "tuk"},   // Turkmen
    {57, "mon"},   // Mongolian
    {58, "mon"},   // MongolianCyr
    {59, "pus"},   // Pashto
    {60, "kur"},   // Kurdish
    {61, "kas"},   // Kashmiri
    {62, "snd"},   // Sindhi
    {63, "bod"},   // Tibetan
    {64, "nep"},   // Nepali
    {65, "san"},   // Sanskrit
    {66, "mar"},   // Marathi
    {67, "ben"},   // Bengali
    {68, "asm"},   // Assamese
    {69, "guj"},   // Gujarati
    {70, "pan"},   // Punjabi
    {71, "ori"},   // Oriya
    {72, "mal"},   // Malayalam
    {73, "kan"},   // Kannada
    {74, "tam"},   // Tamil
    {75, "tel"},   // Telugu
    {76, "sin"},   // Sinhala
    {77, "mya"},   // Burmese
    {78, "khm"},   // Khmer
    {79, "lao"},   // Lao
    {80, "vie"},   // Vietnamese
    {81, "ind"},   // Indonesian
    {82, "tgl"},   // Tagalog
    {83, "msa"},   // MalayRoman
    {84, "msa"},   // MalayArabic
    {85, "amh"},   // Amharic
    {86, "tir"},   // Tigrinya
    {87, "orm"},   // Galla, Oromo
    {88, "som"},   // Somali
    {89, "swa"},   // Swahili
    {90, "kin"},   // Kinyarwanda
    {91, "run"},   // Rundi
    {92, "nya"},   // Nyanja
    {93, "mlg"},   // Malagasy
    {94, "epo"},   // Esperanto
    {128, "cym"},  // Welsh
    {129, "eus"},  // Basque
    {130, "cat"},  // Catalan
    {131, "lat"},  // Latin
    {132, "que"},  // Quechua
    {133, "grn"},  // Guarani
    {134, "aym"},  // Aymara
    {135, "tat"},  // Tatar
    {136, "uig"},  // Uighur
    {137, "dzo"},  // Dzongkha
    {138, "jav"},  // JavaneseRom
};
}  // namespace

const char* macLanguageLetters(const uint32_t code) noexcept
{
    const auto isBefore = [](const MacLanguage& language, const uint32_t wanted) { return language.code < wanted; };
    const auto entry = std::lower_bound(std::begin(LANGUAGES), std::end(LANGUAGES), code, isBefore);
    return entry != std::end(LANGUAGES) && entry->code == code ? entry->letters : "";
}

// The launcher's and the pause menu's text in other languages (Game page > Launcher: "Menu language").
// Text is written in English in the code and looked up by that English: TR("Quit") is the chosen language's text, or
// the English itself when there is no translation. The translations live in tools/i18n/strings.txt, made into
// i18n_strings.inc by tools/i18n_gen.py.
#pragma once
#include <string>

namespace gsq::i18n {
// "system" (the computer's language, when it is one of ours), "english", "german", "french", "spanish", "italian",
// "japanese", "korean", "russian" or "chinese". Cheap to call every frame.
void set_language(const std::string& code);
// The language in use after "system" is resolved (one of the codes above).
const char* language();
// `en` in the current language (the pointer stays valid). An ImGui "##id" tail is kept as it is.
const char* tr(const char* en);
// (A copy: the text may be a temporary.)
inline std::string tr(const std::string& en) { return tr(en.c_str()); }
// The current ImGui context's fonts: ImGui's own, with the characters the translations use merged in (fonts cut down
// to them: Japanese/Korean/Cyrillic, and Chinese). Once per context, before its first frame.
void add_fonts();
// Chinese menus draw the characters Japanese shares in their Chinese forms: call after set_language, before NewFrame.
void prepare_font();
}  // namespace gsq::i18n

#define TR(s) ::gsq::i18n::tr(s)
// Marks English text for translation where it is not translated in place (a table): TR() it where it is shown.
#define TRN(s) s

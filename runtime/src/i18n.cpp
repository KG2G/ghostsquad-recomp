#include "i18n.h"

#include <SDL3/SDL.h>

#include "imgui.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace gsq::i18n {
namespace {
// English, then German, French, Spanish, Italian, Japanese, Korean, Russian and Chinese ("" = no translation: the
// English is shown).
struct Text {
    const char* en;
    const char* lang[8];
};
const Text kTexts[] = {
#include "i18n_strings.inc"
    {"", {"", "", "", "", "", "", "", ""}},  // (the table is never empty)
};
#include "font_jp.inc"  // (kJapaneseFont: NotoSansJP-subset.ttf, embedded by CMake; Korean and Cyrillic too)
#include "font_sc.inc"  // (kChineseFont: NotoSansSC-subset.ttf, the Chinese menus)

constexpr const char* kCodes[] = {"german", "french", "spanish", "italian", "japanese", "korean", "russian", "chinese"};
constexpr int kLangs = int(sizeof kCodes / sizeof *kCodes);
int g_lang = -1;  // -1: English; else the column in kTexts
std::string g_setting;  // the setting last given (set_language is called every frame)
std::mutex g_m;         // (the launcher and the pause menu run on different threads)

const std::unordered_map<std::string_view, const Text*>& table() {
    static const std::unordered_map<std::string_view, const Text*> m = [] {
        std::unordered_map<std::string_view, const Text*> r;
        for (const Text& t : kTexts) r.emplace(t.en, &t);
        return r;
    }();
    return m;
}
const char* lookup(std::string_view en, int lang) {
    const auto it = table().find(en);
    if (it == table().end()) return nullptr;
    const char* t = it->second->lang[lang];
    return t && *t ? t : nullptr;
}
// The computer's language, if we have it ("english" otherwise).
std::string system_language() {
    int n = 0;
    std::string code = "english";
    if (SDL_Locale** l = SDL_GetPreferredLocales(&n)) {
        for (int i = 0; i < n && l[i]; ++i) {
            const char* lg = l[i]->language;
            if (!lg) continue;
            const std::string c = !SDL_strcasecmp(lg, "de") ? "german"
                                  : !SDL_strcasecmp(lg, "fr") ? "french"
                                  : !SDL_strcasecmp(lg, "es") ? "spanish"
                                  : !SDL_strcasecmp(lg, "it") ? "italian"
                                  : !SDL_strcasecmp(lg, "ja") ? "japanese"
                                  : !SDL_strcasecmp(lg, "ko") ? "korean"
                                  : !SDL_strcasecmp(lg, "ru") ? "russian"
                                  : !SDL_strcasecmp(lg, "zh") ? "chinese"
                                  : !SDL_strcasecmp(lg, "en") ? "english"
                                                               : "";
            if (!c.empty()) {
                code = c;
                break;
            }
        }
        SDL_free(l);
    }
    return code;
}
}  // namespace

void set_language(const std::string& code) {
    std::lock_guard lk(g_m);
    if (code == g_setting) return;
    g_setting = code;
    const std::string c = code == "system" || code.empty() ? system_language() : code;
    g_lang = -1;
    for (int i = 0; i < kLangs; ++i)
        if (c == kCodes[i]) g_lang = i;
}

const char* language() { return g_lang < 0 ? "english" : kCodes[g_lang]; }

const char* tr(const char* en) {
    const int lang = g_lang;
    if (lang < 0 || !en || !*en) return en;
    const char* id = std::strstr(en, "##");
    if (!id) {
        const char* t = lookup(en, lang);
        return t ? t : en;
    }
    // "Label##id": the label translated, the id kept (the widget stays the same one in every language).
    const char* t = lookup(std::string_view(en, size_t(id - en)), lang);
    if (!t) return en;
    static std::unordered_map<std::string, std::string> joined;  // (never erased: the pointers stay valid)
    std::lock_guard lk(g_m);
    const std::string key = std::to_string(lang) + en;
    auto it = joined.find(key);
    if (it == joined.end()) it = joined.emplace(key, std::string(t) + id).first;
    return it->second.c_str();
}

namespace {
void add_font(const unsigned char* data, int size, const char* name) {
    if (size < 16) return;  // (built without the font)
    ImFontConfig cfg;
    cfg.MergeMode = true;
    cfg.FontDataOwnedByAtlas = false;  // (ours: static)
    std::snprintf(cfg.Name, sizeof cfg.Name, "%s", name);
    ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), size, 0.0f, &cfg);
}
}  // namespace

void add_fonts() {
    ImGui::GetIO().Fonts->AddFontDefault();
    add_font(kJapaneseFont, int(sizeof kJapaneseFont), "Noto Sans CJK JP (subset)");
    add_font(kChineseFont, int(sizeof kChineseFont), "Noto Sans CJK SC (subset)");
    prepare_font();
}

void prepare_font() {
    if (!ImGui::GetCurrentContext()) return;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    if (atlas->Fonts.empty()) return;
    ImFont* font = atlas->Fonts[0];
    // A character both have is drawn by the first that has it: Chinese menus put the Chinese one first.
    auto named = [&](const char* n) {
        for (int i = 1; i < font->Sources.Size; ++i)
            if (std::strstr(font->Sources[i]->Name, n)) return i;
        return -1;
    };
    const int jp = named("CJK JP"), sc = named("CJK SC");
    if (jp < 0 || sc < 0) return;
    if ((g_lang == 7) != (sc < jp)) {
        std::swap(font->Sources[jp], font->Sources[sc]);
        font->ClearOutputData();  // (glyphs baked again, from the new order)
    }
}
}  // namespace gsq::i18n

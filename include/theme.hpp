#pragma once
#include <SDL2/SDL.h>
#include <string>

enum ThemeId {
    THEME_GITHUB_DARK = 0,
    THEME_SWITCH_DARK = 1
};

struct Palette {
    SDL_Color bg;
    SDL_Color headerBg;
    SDL_Color footerBg;
    SDL_Color divider;
    SDL_Color cardBg;
    SDL_Color cardFocusBg;
    SDL_Color cardBorder;
    SDL_Color primaryBg;
    SDL_Color primaryFocusBg;
    SDL_Color primaryBorder;
    SDL_Color focusRing;
    SDL_Color tabBarBg;
    SDL_Color tabActiveBg;
    SDL_Color tabActiveBorder;
    SDL_Color textPrimary;
    SDL_Color textSecondary;
    SDL_Color textMuted;
    SDL_Color accent;
    SDL_Color accentSoftBg;
    SDL_Color green;
    SDL_Color greenSoftBg;
    SDL_Color gold;
    SDL_Color goldSoftBg;
    SDL_Color pink;
    SDL_Color pinkSoftBg;
    SDL_Color red;
    SDL_Color pillBg;
    SDL_Color codeBg;
    SDL_Color quoteBar;
    SDL_Color keyBg;
    SDL_Color keyText;
};

enum IconId {
    ICON_NONE = 0,
    ICON_STAR,
    ICON_HEART_FILL,
    ICON_HEART_LINE,
    ICON_SEARCH,
    ICON_DOWNLOAD,
    ICON_TAG,
    ICON_CHECK,
    ICON_REFRESH,
    ICON_SETTINGS,
    ICON_SORT,
    ICON_FOLDER,
    ICON_ZIP,
    ICON_USER,
    ICON_FORK,
    ICON_GLOBE
};

extern int gThemeId;
const Palette& curTheme();

void uiClearCaches();

void uiFillRect(SDL_Renderer* ren, int x, int y, int w, int h, SDL_Color c);
void uiFillRound(SDL_Renderer* ren, int x, int y, int w, int h, int r, SDL_Color c);
void uiStrokeRound(SDL_Renderer* ren, int x, int y, int w, int h, int r, int thick, SDL_Color c);
void uiDrawIcon(SDL_Renderer* ren, IconId id, int cx, int cy, int size, SDL_Color c);

SDL_Color languageColor(const std::string& lang);
std::string sanitizeUtf8(const std::string& input);

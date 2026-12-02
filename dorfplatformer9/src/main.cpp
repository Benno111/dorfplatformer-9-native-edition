#include "Campaign.h"
#include "InputSystem.h"
#include "SimulationClock.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_mixer/SDL_mixer.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <set>
#include <sstream>
#include <tuple>

namespace {
namespace fs = std::filesystem;
constexpr int width = 640;
constexpr int height = 360;
constexpr char gameVersion[] = DORF_VERSION;
#if defined(SDL_PLATFORM_IOS)
constexpr bool ios = true;
#else
constexpr bool ios = false;
#endif
#if defined(SDL_PLATFORM_LINUX)
constexpr bool nativeGameplay = true;
#else
constexpr bool nativeGameplay = ios;
#endif
#if defined(SDL_PLATFORM_ANDROID)
constexpr bool mobile = true;
#else
constexpr bool mobile = ios;
#endif

int phoneViewWidth(int pixelWidth, int pixelHeight) {
    if (pixelHeight <= 0) return width;
    return std::max(width, static_cast<int>(std::lround(double(pixelWidth) * height / pixelHeight)));
}

constexpr float redPipeYOffset = 3;
constexpr Uint64 frameBudget(Uint64 framesPerSecond) {
    return (SDL_NS_PER_SECOND + framesPerSecond - 1) / framesPerSecond;
}
using Key = std::pair<std::string, int>;

template<class T, auto destroy>
using Owned = std::unique_ptr<T, decltype(destroy)>;

struct Image {
    Owned<SDL_Texture, SDL_DestroyTexture> texture{nullptr, SDL_DestroyTexture};
    Owned<SDL_Surface, SDL_DestroySurface> colorSource{nullptr, SDL_DestroySurface};
    mutable std::map<int, Owned<SDL_Texture, SDL_DestroyTexture>> colors;
    float x = 0, y = 0, w = 0, h = 0;
};

SDL_Color shiftHue(Uint8 red, Uint8 green, Uint8 blue, Uint8 alpha, int effect) {
    const float r = red / 255.0f;
    const float g = green / 255.0f;
    const float b = blue / 255.0f;
    const float value = std::max({r, g, b});
    const float chroma = value - std::min({r, g, b});
    float hue = 0;
    if (chroma > 0) {
        hue = value == r ? (g - b) / chroma :
              value == g ? (b - r) / chroma + 2 : (r - g) / chroma + 4;
    }
    hue += effect * (6.0f / 200.0f);
    const auto channel = [&](float offset) {
        const float k = std::fmod(hue + offset + 12, 6.0f);
        return static_cast<Uint8>(std::lround(255 * (value - chroma * std::clamp(
            std::min(k, 4 - k), 0.0f, 1.0f))));
    };
    return {channel(5), channel(3), channel(1), alpha};
}

struct Audio {
    Owned<MIX_Mixer, MIX_DestroyMixer> mixer{nullptr, MIX_DestroyMixer};
    struct MusicTrack {
        Owned<MIX_Track, MIX_DestroyTrack> track{nullptr, MIX_DestroyTrack};
        Key current;
        float gain = -1;
        float frequency = 1;
    };

    MusicTrack dayMusic;
    MusicTrack nightMusic;
    Owned<MIX_Track, MIX_DestroyTrack> sequence{nullptr, MIX_DestroyTrack};
    std::map<Key, Owned<MIX_Audio, MIX_DestroyAudio>> clips;

    Audio() {
        if (MIX_Init()) {
            mixer.reset(MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr));
            if (mixer) {
                dayMusic.track.reset(MIX_CreateTrack(mixer.get()));
                nightMusic.track.reset(MIX_CreateTrack(mixer.get()));
                sequence.reset(MIX_CreateTrack(mixer.get()));
            }
        }
    }

    ~Audio() {
        dayMusic.track.reset();
        nightMusic.track.reset();
        sequence.reset();
        clips.clear();
        mixer.reset();
        MIX_Quit();
    }

    MIX_Audio* get(const Key& key) const {
        const auto it = clips.find(key);
        return it == clips.end() ? nullptr : it->second.get();
    }

    void play(const Key& key) const {
        if (auto* clip = get(key)) MIX_PlayAudio(mixer.get(), clip);
    }

    void playSequence(const Key& key) const {
        if (!sequence) return;
        MIX_StopTrack(sequence.get(), 0);
        if (auto* clip = get(key); clip && MIX_SetTrackAudio(sequence.get(), clip)) {
            MIX_PlayTrack(sequence.get(), 0);
        }
    }

    void loop(MusicTrack& music, const Key& key, float gain, float frequency = 1) {
        auto* track = music.track.get();
        if (!track) return;
        if (gain != music.gain) {
            MIX_SetTrackGain(track, gain);
            music.gain = gain;
        }
        if (frequency != music.frequency) {
            MIX_SetTrackFrequencyRatio(track, frequency);
            music.frequency = frequency;
        }
        if (key == music.current) return;
        music.current = key;
        MIX_StopTrack(track, 0);
        auto* clip = get(key);
        if (!clip || !MIX_SetTrackAudio(track, clip)) return;
        const auto options = SDL_CreateProperties();
        if (options) {
            SDL_SetNumberProperty(options, MIX_PROP_PLAY_LOOPS_NUMBER, -1);
            MIX_PlayTrack(track, options);
            SDL_DestroyProperties(options);
        }
    }
};

bool tileCollides(int type) {
    switch (type) {
    case 1: case 15: case 17: case 19: case 24: case 25:
        return false;
    default:
        return true;
    }
}

void importMask(SDL_Surface* source, const Image& image, int type, Campaign& game) {
    if (!tileCollides(type)) return;
    auto& boxes = game.collision.at(type);
    const int columns = static_cast<int>(std::ceil(image.w * 0.5f));
    const int rows = static_cast<int>(std::ceil(image.h * 0.5f));
    const double left = -image.x * 0.5;
    const double top = image.y * 0.5 + (type == 16 ? redPipeYOffset : 0);
    for (int y = 0; y < rows; ++y) {
        int run = -1;
        for (int x = 0; x <= columns; ++x) {
            Uint8 alpha = 0;
            if (x < columns) {
                const int sx = std::min(source->w - 1, (2 * x + 1) * source->w / (2 * columns));
                const int sy = std::min(source->h - 1, (2 * y + 1) * source->h / (2 * rows));
                SDL_ReadSurfacePixel(source, sx, sy, nullptr, nullptr, nullptr, &alpha);
            }
            if (alpha >= 128 && run < 0) run = x;
            if (alpha < 128 && run >= 0) {
                const double bottom = top - y - 1;
                const double right = left + x;
                const auto previous = std::find_if(boxes.rbegin(), boxes.rend(), [&](const Box& box) {
                    return box.left == left + run && box.right == right && box.bottom == bottom + 1;
                });
                if (previous != boxes.rend()) previous->bottom = bottom;
                else boxes.push_back({left + run, right, bottom, bottom + 1});
                run = -1;
            }
        }
    }
}

struct PauseBlur {
    using Texture = Owned<SDL_Texture, SDL_DestroyTexture>;
    std::array<Texture, 4> layers{{
        {nullptr, SDL_DestroyTexture}, {nullptr, SDL_DestroyTexture},
        {nullptr, SDL_DestroyTexture}, {nullptr, SDL_DestroyTexture},
    }};

    bool native;
    int sceneWidth = 0;
    int sceneHeight = 0;
    int sceneLogicalWidth = 0;

    static Texture makeLayer(SDL_Renderer* renderer, int w, int h) {
        Texture layer(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
                                       SDL_TEXTUREACCESS_TARGET, w, h), SDL_DestroyTexture);
        if (layer) {
            SDL_SetTextureBlendMode(layer.get(), SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(layer.get(), SDL_SCALEMODE_LINEAR);
        }
        return layer;
    }

    PauseBlur(SDL_Renderer* renderer, bool native) : native(native) {
        for (std::size_t i = 1; i < layers.size(); ++i) {
            layers[i] = makeLayer(renderer, width >> i, height >> i);
            if (!layers[i]) break;
        }
    }

    bool begin(SDL_Renderer* renderer, int logicalWidth = width) {
        if (!layers.back()) return false;
        int w = logicalWidth, h = height;
        if (native) {
            SDL_FRect presentation{};
            if (!SDL_GetRenderLogicalPresentationRect(renderer, &presentation)) return false;
            w = static_cast<int>(std::lround(presentation.w));
            h = static_cast<int>(std::lround(presentation.h));
            if (w <= 0 || h <= 0) return false;
        }
        if (w != sceneWidth || h != sceneHeight || logicalWidth != sceneLogicalWidth) {
            auto layer = makeLayer(renderer, w, h);
            if (!layer || !SDL_SetRenderTarget(renderer, layer.get())) return false;
            if (native && !SDL_SetRenderLogicalPresentation(renderer, logicalWidth, height,
                                                             SDL_LOGICAL_PRESENTATION_STRETCH)) {
                SDL_SetRenderTarget(renderer, nullptr);
                return false;
            }
            layers.front() = std::move(layer);
            sceneWidth = w;
            sceneHeight = h;
            sceneLogicalWidth = logicalWidth;
            return true;
        }
        return SDL_SetRenderTarget(renderer, layers.front().get());
    }

    void composite(SDL_Renderer* renderer, const SDL_FRect* button) const {
        // Repeated 2:1 linear filtering softens the scene before upscaling it.
        bool blurred = true;
        for (std::size_t i = 1; i < layers.size(); ++i) {
            if (!SDL_SetRenderTarget(renderer, layers[i].get()) ||
                !SDL_RenderTexture(renderer, layers[i - 1].get(), nullptr, nullptr)) {
                blurred = false;
                break;
            }
        }
        SDL_SetRenderTarget(renderer, nullptr);
        SDL_RenderTexture(renderer, blurred && !button ? layers.back().get() : layers.front().get(),
                          nullptr, nullptr);
        if (blurred && button) {
            const SDL_Rect clip{static_cast<int>(button->x), static_cast<int>(button->y),
                                static_cast<int>(button->w), static_cast<int>(button->h)};
            if (SDL_SetRenderClipRect(renderer, &clip)) {
                SDL_RenderTexture(renderer, layers.back().get(), nullptr, nullptr);
            }
            SDL_SetRenderClipRect(renderer, nullptr);
        }
    }
};

struct MenuArt {
    fs::path fontPath;
    mutable std::map<int, Owned<TTF_Font, TTF_CloseFont>> fonts;
    mutable std::map<std::pair<int, std::string>, Owned<SDL_Texture, SDL_DestroyTexture>> labels;
    mutable std::map<std::pair<int, int>, Owned<SDL_Texture, SDL_DestroyTexture>> buttons;
    SDL_FRect presentation{0, 0, width, height};
    int logicalWidth = width;

    void updatePresentation(SDL_Renderer* renderer, int viewWidth) {
        SDL_FRect next{};
        if (!SDL_GetRenderLogicalPresentationRect(renderer, &next) || next.w <= 0 || next.h <= 0) return;
        if (next.w != presentation.w || next.h != presentation.h || viewWidth != logicalWidth) {
            labels.clear();
            fonts.clear();
            buttons.clear();
        }
        presentation = next;
        logicalWidth = viewWidth;
    }

    void drawAtPixels(SDL_Renderer* renderer, SDL_Texture* texture, float x, float y,
                      SDL_Color color) const {
        const float sx = presentation.w / logicalWidth;
        const float sy = presentation.h / height;
        const float left = std::round(presentation.x + x * sx - texture->w / 2.0f);
        const float top = std::round(presentation.y + y * sy - texture->h / 2.0f);
        const SDL_FRect rect{(left - presentation.x) / sx, (top - presentation.y) / sy,
                             texture->w / sx, texture->h / sy};
        SDL_SetTextureColorMod(texture, color.r, color.g, color.b);
        SDL_RenderTexture(renderer, texture, nullptr, &rect);
    }

    void button(SDL_Renderer* renderer, const SDL_FRect& rect, SDL_Color color) const {
        const int w = std::max(1, static_cast<int>(std::lround(rect.w * presentation.w / logicalWidth)));
        const int h = std::max(1, static_cast<int>(std::lround(rect.h * presentation.h / height)));
        const auto key = std::make_pair(w, h);
        auto cached = buttons.find(key);
        if (cached == buttons.end()) {
            const float radius = std::min(6 * presentation.h / height, std::min(w, h) / 2.0f);
            Owned<SDL_Surface, SDL_DestroySurface> surface(
                SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
            if (!surface) throw std::runtime_error(SDL_GetError());
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const float dx = std::max(0.0f, std::abs(x + 0.5f - w / 2.0f) - (w / 2.0f - radius));
                    const float dy = std::max(0.0f, std::abs(y + 0.5f - h / 2.0f) - (h / 2.0f - radius));
                    const auto alpha = static_cast<Uint8>(255 * std::clamp(radius + 0.5f - std::hypot(dx, dy), 0.0f, 1.0f));
                    SDL_WriteSurfacePixel(surface.get(), x, y, 255, 255, 255, alpha);
                }
            }
            Owned<SDL_Texture, SDL_DestroyTexture> texture(
                SDL_CreateTextureFromSurface(renderer, surface.get()), SDL_DestroyTexture);
            if (!texture) throw std::runtime_error(SDL_GetError());
            SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(texture.get(), SDL_SCALEMODE_LINEAR);
            cached = buttons.emplace(key, std::move(texture)).first;
        }
        drawAtPixels(renderer, cached->second.get(), rect.x + rect.w / 2, rect.y + rect.h / 2, color);
    }

    void label(SDL_Renderer* renderer, float x, float y, int size, const std::string& value,
               SDL_Color color = {255, 255, 255, 255}) const {
        if (fontPath.empty()) {
            SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
            SDL_RenderDebugText(renderer, x - value.size() * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE / 2.0f,
                                y - SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE / 2.0f, value.c_str());
            return;
        }
        const int pixels = std::max(1, static_cast<int>(std::lround(size * presentation.h / height)));
        const auto key = std::make_pair(pixels, value);
        auto rendered = labels.find(key);
        if (rendered == labels.end()) {
            auto font = fonts.find(pixels);
            if (font == fonts.end()) {
                Owned<TTF_Font, TTF_CloseFont> face(
                    TTF_OpenFont(fontPath.string().c_str(), static_cast<float>(pixels)), TTF_CloseFont);
                if (!face) throw std::runtime_error("Could not load menu font: " + std::string(SDL_GetError()));
                TTF_SetFontHinting(face.get(), TTF_HINTING_LIGHT);
                font = fonts.emplace(pixels, std::move(face)).first;
            }
            Owned<SDL_Surface, SDL_DestroySurface> surface(
                TTF_RenderText_Blended(font->second.get(), value.c_str(), value.size(), {255, 255, 255, 255}),
                SDL_DestroySurface);
            if (!surface) throw std::runtime_error(SDL_GetError());
            Owned<SDL_Texture, SDL_DestroyTexture> texture(
                SDL_CreateTextureFromSurface(renderer, surface.get()), SDL_DestroyTexture);
            if (!texture) throw std::runtime_error(SDL_GetError());
            SDL_SetTextureScaleMode(texture.get(), SDL_SCALEMODE_LINEAR);
            SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND);
            rendered = labels.emplace(key, std::move(texture)).first;
        }
        drawAtPixels(renderer, rendered->second.get(), x, y, color);
    }
};

struct Media {
    SDL_Renderer* renderer;
    PauseBlur pauseBlur;
    MenuArt menuArt;
    std::map<Key, Image> images;
    mutable std::set<Key> missingImages;
    Audio audio;
    std::size_t soundCount = 0;

    Media(SDL_Renderer* renderer, bool nativeScene) : renderer(renderer), pauseBlur(renderer, nativeScene) {}

    void load(const fs::path& root, Campaign& game, bool verifyUiPixels) {
        auto file = openGameData(root / "media.txt");
        std::string line;
        while (std::getline(file, line)) {
            std::istringstream entry(line);
            std::string kind, group, path;
            int index;
            if (!(entry >> kind >> group >> index >> path)) {
                throw std::runtime_error("Invalid asset manifest entry: " + line);
            }
            const auto fullPath = (root / path).string();
            const Key key{group, index};
            if (kind == "font") {
                menuArt.fontPath = fullPath;
                continue;
            }
            if (kind == "license") continue;
            if (kind == "sound") {
                if (audio.mixer) {
                    auto* clip = MIX_LoadAudio(audio.mixer.get(), fullPath.c_str(), true);
                    if (!clip) throw std::runtime_error("Could not decode " + fullPath + " (" + SDL_GetError() + ")");
                    audio.clips.emplace(key, Owned<MIX_Audio, MIX_DestroyAudio>(clip, MIX_DestroyAudio));
                }
                ++soundCount;
                continue;
            }
            Image image;
            float resolution;
            if (kind != "image" || !(entry >> image.x >> image.y >> resolution) || resolution <= 0) {
                throw std::runtime_error("Invalid media entry for " + path);
            }
            int flip = SDL_FLIP_NONE;
            if (entry >> std::ws; !entry.eof()) {
                if (!(entry >> flip) || flip < SDL_FLIP_NONE || flip > SDL_FLIP_HORIZONTAL_AND_VERTICAL) {
                    throw std::runtime_error("Invalid asset orientation for " + path);
                }
            }
            Owned<SDL_Surface, SDL_DestroySurface> surface(IMG_Load(fullPath.c_str()), SDL_DestroySurface);
            if (!surface) throw std::runtime_error("Could not load " + fullPath + " (" + SDL_GetError() + ")");
            if (flip != SDL_FLIP_NONE && !SDL_FlipSurface(surface.get(), static_cast<SDL_FlipMode>(flip))) {
                throw std::runtime_error("Could not mirror " + fullPath + " (" + SDL_GetError() + ")");
            }
            if (verifyUiPixels && (group == "player" || group == "player_face" ||
                                   group == "hud_day" || group == "hud_digit" || group == "touch_button" ||
                                   group == "sky" || group == "boss_sky" || group == "menu")) {
                Uint8 alpha = 0;
                for (int y = 0; y < surface->h && alpha == 0; ++y) {
                    for (int x = 0; x < surface->w && alpha == 0; ++x) {
                        if (!SDL_ReadSurfacePixel(surface.get(), x, y, nullptr, nullptr, nullptr, &alpha)) {
                            throw std::runtime_error(SDL_GetError());
                        }
                    }
                }
                if (alpha == 0) throw std::runtime_error("Transparent game artwork: " + fullPath);
            }
            image.x /= resolution;
            image.y /= resolution;
            image.w = surface->w / resolution;
            image.h = surface->h / resolution;
            image.texture.reset(SDL_CreateTextureFromSurface(renderer, surface.get()));
            if (!image.texture) throw std::runtime_error(SDL_GetError());
            if (group == "tile") importMask(surface.get(), image, index, game);
            if (group == "player") image.colorSource = std::move(surface);
            images.emplace(key, std::move(image));
        }
    }

    SDL_Texture* spriteTexture(const Image& image, int color) const {
        if (color == 0 || !image.colorSource) return image.texture.get();
        const auto existing = image.colors.find(color);
        if (existing != image.colors.end()) return existing->second.get();
        Owned<SDL_Surface, SDL_DestroySurface> surface(
            SDL_ConvertSurface(image.colorSource.get(), SDL_PIXELFORMAT_RGBA32), SDL_DestroySurface);
        if (!surface) return image.texture.get();
        for (int y = 0; y < surface->h; ++y) {
            for (int x = 0; x < surface->w; ++x) {
                Uint8 r, g, b, a;
                if (!SDL_ReadSurfacePixel(surface.get(), x, y, &r, &g, &b, &a) || a == 0) continue;
                const auto pixel = shiftHue(r, g, b, a, color);
                SDL_WriteSurfacePixel(surface.get(), x, y, pixel.r, pixel.g, pixel.b, pixel.a);
            }
        }
        Owned<SDL_Texture, SDL_DestroyTexture> texture(SDL_CreateTextureFromSurface(renderer, surface.get()),
                                                       SDL_DestroyTexture);
        if (!texture) return image.texture.get();
        return image.colors.emplace(color, std::move(texture)).first->second.get();
    }

    const Image* findImage(const Key& key) const {
        const auto found = images.find(key);
        if (found != images.end()) return &found->second;
        if (missingImages.insert(key).second) {
            SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Missing image %s costume %d",
                        key.first.c_str(), key.second);
        }

        // Older or incomplete asset sets can lack an animation frame.
        // Use the matching standing layer so the player stays visible.
        const Key fallback = key.first == "transition" || key.first == "player" ? Key{"player", 1} :
                             key.first == "player_face" ? Key{"player_face", 2} : Key{};
        const auto replacement = images.find(fallback);
        return replacement == images.end() ? nullptr : &replacement->second;
    }

    void sprite(const Key& key, float x, float y, float scale = 1, bool flip = false, int color = 0, Uint8 alpha = 255, double degrees = 0) const {
        const auto* image = findImage(key);
        if (!image) return;
        const float pivot = flip ? image->w - image->x : image->x;
        const SDL_FRect rect{x - pivot * scale, y - image->y * scale, image->w * scale, image->h * scale};
        auto* texture = spriteTexture(*image, color);
        if (alpha != 255) SDL_SetTextureAlphaMod(texture, alpha);
        SDL_RenderTextureRotated(renderer, texture, nullptr, &rect, degrees, nullptr,
                                 flip ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE);
        if (alpha != 255) SDL_SetTextureAlphaMod(texture, 255);
    }

    void fitted(const Key& key, SDL_FRect rect, Uint8 alpha = 255) const {
        const auto* image = findImage(key);
        if (!image) return;
        auto* texture = image->texture.get();
        if (alpha != 255) SDL_SetTextureAlphaMod(texture, alpha);
        SDL_RenderTexture(renderer, texture, nullptr, &rect);
        if (alpha != 255) SDL_SetTextureAlphaMod(texture, 255);
    }

    void backdrop(const Key& key, bool widescreen = true, int viewWidth = width) const {
        const float artworkWidth = widescreen ? viewWidth : 480;
        const SDL_FRect rect{(viewWidth - artworkWidth) / 2, 0, artworkWidth, height};
        if (const auto* image = findImage(key)) SDL_RenderTexture(renderer, image->texture.get(), nullptr, &rect);
    }
};

void fill(SDL_Renderer* renderer, SDL_FRect box, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    SDL_RenderFillRect(renderer, &box);
}

constexpr SDL_FRect leftButton{14, 262, 84, 84};
constexpr SDL_FRect rightButton{110, 262, 84, 84};
constexpr SDL_FRect jumpButton{width - 98, 262, 84, 84};
constexpr SDL_FRect downButton{width - 194, 262, 84, 84};
constexpr SDL_FRect fireButton{width - 98, 166, 84, 84};
constexpr SDL_FRect pauseButton{width - 56, 12, 44, 44};

struct ScreenLayout {
    int viewWidth = width;
    SDL_FRect left = leftButton, right = rightButton, jump = jumpButton;
    SDL_FRect down = downButton, fire = fireButton, pause = pauseButton;
    float hudX = 0, hudY = 0;

    explicit ScreenLayout(int viewportWidth = width) : viewWidth(viewportWidth) {
        const int extra = viewWidth - width;
        for (auto* button : {&jump, &down, &fire, &pause}) button->x += extra;
    }

    void applySafeArea(const SDL_Rect& safe) {
        hudX = static_cast<float>(std::max(0, safe.x));
        hudY = static_cast<float>(std::max(0, safe.y));
        const auto rightInset = static_cast<float>(std::max(0, viewWidth - safe.x - safe.w));
        const auto bottomInset = static_cast<float>(std::max(0, height - safe.y - safe.h));
        left.x += hudX;
        right.x += hudX;
        jump.x -= rightInset;
        down.x -= rightInset;
        fire.x -= rightInset;
        pause.x -= rightInset;
        for (auto* button : {&left, &right, &jump, &down, &fire}) button->y -= bottomInset;
        pause.y += hudY;
    }
};

struct Touch {
    std::map<SDL_FingerID, SDL_FPoint> points;
    bool visible = false;

    void handle(const SDL_Event& event, SDL_Renderer* renderer) {
        if (event.type == SDL_EVENT_FINGER_UP) {
            points.erase(event.tfinger.fingerID);
        } else if (event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_FINGER_MOTION) {
            int w = 0, h = 0;
            if (auto* window = SDL_GetRenderWindow(renderer)) SDL_GetWindowSize(window, &w, &h);
            SDL_FPoint point{};
            SDL_RenderCoordinatesFromWindow(renderer, event.tfinger.x * w, event.tfinger.y * h,
                                            &point.x, &point.y);
            points[event.tfinger.fingerID] = point;
            visible = true;
        }
    }

    Controls controls(const ScreenLayout& layout = ScreenLayout{}) const {
        Controls result;
        bool left = false, right = false;
        for (const auto& [id, p] : points) {
            left |= SDL_PointInRectFloat(&p, &layout.left);
            right |= SDL_PointInRectFloat(&p, &layout.right);
            result.down |= SDL_PointInRectFloat(&p, &layout.down);
            result.jump |= SDL_PointInRectFloat(&p, &layout.jump);
            result.fire |= SDL_PointInRectFloat(&p, &layout.fire);
        }
        result.move = float(right) - float(left);
        return result;
    }
};

enum class MenuAction { Play, Exit, Resume, Title };

struct MenuButton {
    SDL_FRect rect;
    std::string label;
    MenuAction action;
};

struct MenuState {
    int focus = 0;

    std::vector<MenuButton> buttons(const Campaign& game, int viewWidth = width) const {
        const float x = viewWidth / 2.0f - 108;
        if (game.scene == Scene::Title) {
            if (game.levels.empty()) return {{{x, 267, 216, 44}, "Exit", MenuAction::Exit}};
            return {{{viewWidth / 2.0f - 146, 267, 176, 44}, "Play", MenuAction::Play},
                    {{viewWidth / 2.0f + 42, 267, 104, 44}, "Exit", MenuAction::Exit}};
        }
        if (game.paused) {
            return {{{x, 133, 216, 38}, "Resume", MenuAction::Resume},
                    {{x, 178, 216, 38}, "Title screen", MenuAction::Title},
                    {{x, 223, 216, 38}, "Exit", MenuAction::Exit}};
        }
        if (game.scene == Scene::Expired && game.elapsed >= Campaign::worldEchoSeconds) {
            return {{{x, 176, 216, 44}, "Title screen", MenuAction::Title}};
        }
        return {};
    }

    void navigate(const std::vector<MenuButton>& buttons, int direction) {
        const auto count = static_cast<int>(buttons.size());
        if (count == 0) return;
        focus = (focus + direction + count) % count;
    }

    bool activate(Campaign& game, const MenuButton& button) {
        switch (button.action) {
        case MenuAction::Play: game.start(); break;
        case MenuAction::Exit: return false;
        case MenuAction::Resume: game.paused = false; break;
        case MenuAction::Title:
            game.scene = Scene::Title;
            game.paused = false;
            break;
        }
        focus = 0;
        return true;
    }
};

void drawMenuButtons(const Media& media, const Campaign& game, const MenuState& menu, int viewWidth) {
    auto* renderer = media.renderer;
    const auto buttons = menu.buttons(game, viewWidth);
    for (std::size_t i = 0; i < buttons.size(); ++i) {
        const auto& button = buttons[i];
        const auto& rect = button.rect;
        const bool focused = static_cast<int>(i) == menu.focus;
        const SDL_Color face = focused ? SDL_Color{154, 238, 214, 255} : SDL_Color{31, 36, 58, 255};
        const SDL_Color ink = focused ? SDL_Color{21, 39, 45, 255} : SDL_Color{255, 255, 255, 255};
        media.menuArt.button(renderer, rect, face);
        media.menuArt.label(renderer, rect.x + rect.w / 2, rect.y + rect.h / 2, 20, button.label, ink);
    }
}

void drawTouchControls(const Media& media, Power power, const ScreenLayout& layout) {
    media.fitted({"touch_button", 1}, layout.left);
    media.fitted({"touch_button", 2}, layout.right);
    media.fitted({"touch_button", 3}, layout.jump);
    media.fitted({"touch_button", 4}, layout.down);
    if (power == Power::Full) media.fitted({"touch_button", 5}, layout.fire);
}

void drawGlobe(const Media& media, const Campaign& game, int viewWidth) {
    constexpr float referenceWidth = 480;
    const auto* backdrop = media.findImage({"ending", 1});
    if (backdrop) {
        // Scratch limits the costume to 150% of the authored stage dimensions.
        const auto scale = std::min({1.0f, 1.5f * referenceWidth / backdrop->w, 1.5f * height / backdrop->h});
        media.sprite({"ending", 1}, viewWidth / 2.0f, height / 2.0f, scale);
    }
    constexpr float growthPerStep = 0.95f / ((720 * 2 + 25 + 50) * 3);
    const auto steps = static_cast<float>(200 * game.elapsed / Campaign::endingFadeSeconds);
    if (game.scene == Scene::Intro) {
        media.sprite({"ending", 2}, viewWidth / 2.0f, height / 2.0f,
                     0.05f + growthPerStep * std::min(steps, 60.0f));
    } else {
        const auto progress = std::clamp(steps / 200, 0.0f, 1.0f);
        media.sprite({"ending", 2}, viewWidth / 2.0f, height / 2.0f, 0.5f - growthPerStep * 200 * progress,
                     false, 0, static_cast<Uint8>(255 * (1 - progress)));
    }
}

void draw(Media& media, const Campaign& game, const MenuState& menu, bool touch,
          const ScreenLayout& layout = ScreenLayout{}) {
    const auto& pauseButton = layout.pause;
    const int viewWidth = layout.viewWidth;
    const SDL_FRect viewport{0, 0, static_cast<float>(viewWidth), height};
    auto* renderer = media.renderer;
    media.menuArt.updatePresentation(renderer, viewWidth);
    SDL_SetRenderDrawColor(renderer, 40, 81, 135, 255);
    SDL_RenderClear(renderer);
    if (game.scene == Scene::Title) {
        fill(renderer, viewport, {18, 15, 31, 255});
        media.backdrop({"menu", 1}, false, viewWidth);
        fill(renderer, {(viewWidth - 480) / 2.0f, 0, 480, 117}, {18, 15, 31, 181});
        const float titleY = 51 + layout.hudY;
        media.menuArt.label(renderer, viewWidth / 2.0f, titleY, 40, "Dorfplatformer 9");
        media.menuArt.label(renderer, viewWidth / 2.0f, titleY + 34, 20, "Native Edition");
        fill(renderer, {(viewWidth - 480) / 2.0f, 248, 480, 112}, {18, 15, 31, 213});
        if (game.levels.empty()) {
            media.menuArt.label(renderer, viewWidth / 2.0f, 253, 14, "No playable levels");
        }
        drawMenuButtons(media, game, menu, viewWidth);
        media.menuArt.label(renderer, viewWidth / 2.0f, std::min(332.0f, layout.jump.y + layout.jump.h + 2),
                            14, std::string("Version ") + gameVersion);
        SDL_RenderPresent(renderer);
        return;
    }

    if (!game.paused && (game.scene == Scene::Ending || game.scene == Scene::Intro)) {
        fill(renderer, viewport, {0, 0, 0, 255});
        drawGlobe(media, game, viewWidth);
        SDL_RenderPresent(renderer);
        return;
    }
    if (game.scene == Scene::Expired && game.elapsed >= Campaign::worldEchoSeconds) {
        fill(renderer, viewport, {0, 0, 0, 255});
        media.backdrop({"game_over", 2}, false, viewWidth);
        media.menuArt.label(renderer, viewWidth / 2.0f, 150, 26, "Game Over", {255, 112, 112, 255});
        drawMenuButtons(media, game, menu, viewWidth);
        SDL_RenderPresent(renderer);
        return;
    }

    const bool drawingToBlur = (game.paused || game.scene == Scene::Play) && media.pauseBlur.begin(renderer, viewWidth);
    if (drawingToBlur) SDL_RenderClear(renderer);

    const float xMid = viewWidth / 2.0f - static_cast<float>(game.camera);
    const float yMid = height / 2.0f + game.upper;
    const int sky = game.backdropIndex();
    media.backdrop({"sky", sky}, true, viewWidth);
    if (sky == 7) media.sprite({"boss_sky", 7}, viewWidth / 2.0f, height / 2.0f);
    const float darkness = game.darkness();
    if (darkness > 0) {
        const float fade = darkness * darkness * (3 - 2 * darkness);
        fill(renderer, viewport, {0, 0, 0, static_cast<Uint8>(std::lround(255 * fade))});
    }
    if (game.scene == Scene::Pipe) {
        const auto variant = static_cast<int>(game.power) + 1;
        media.sprite({"transition", variant + 3}, xMid + static_cast<float>(game.player.x),
                     yMid - static_cast<float>(game.pipeSpriteY()) - 18, 0.25f, game.facing < 0);
    }
    std::set<std::tuple<double, double, int>> drawnPipes;
    for (const auto& object : game.level().objects) {
        if (std::abs(object.position.x - game.camera) > viewWidth / 2 + 90 ||
            std::abs(object.position.y - game.upper) > 450) continue;
        const auto x = xMid + static_cast<float>(object.position.x);
        const auto y = yMid - static_cast<float>(object.position.y);
        switch (object.type) {
        case 1: case 15: case 17: case 19: case 24: case 25: break;
        default:
            if ((object.type == 16 || object.type == 18) &&
                !drawnPipes.emplace(object.position.x, object.position.y, object.type).second) break;
            media.sprite({"tile", object.type}, x, y - (object.type == 16 ? redPipeYOffset : 0), 0.5f);
            break;
        }
    }
    const Point exit = game.exitPosition();
    if ((exit.y > 400) == (game.upper != 0) && std::abs(exit.x - game.camera) < viewWidth / 2 + 40) {
        const auto x = xMid + static_cast<float>(exit.x);
        const auto y = yMid - static_cast<float>(exit.y);
        media.sprite({"flag", 1}, x, y);
        media.sprite({"flag_icon", 1}, x, y);
    }
    for (const auto& actor : game.actors) {
        const bool defeated = actor.health <= 0;
        const bool stomped = actor.death == ActorDeath::Stomp;
        const bool launched = actor.death == ActorDeath::Launch;
        const bool burning = actor.death == ActorDeath::Fire;
        if (std::abs(actor.position.x - game.camera) > viewWidth / 2 + 80 ||
            (defeated && !stomped && !launched && !burning)) continue;
        const auto x = xMid + static_cast<float>(actor.position.x);
        const auto y = yMid - static_cast<float>(actor.position.y) - 13;
        const auto alpha = static_cast<Uint8>(stomped ?
            255 * std::clamp(actor.cooldown / Actor::stompFadeSeconds, 0.0, 1.0) : 255);
        if (actor.type == 24) {
            media.sprite({"guard", 1}, x, y, 0.4f, !launched && actor.direction < 0, 0, alpha, launched ? 180 : 0);
        } else if (stomped) {
            // Ball_2 is the flattened stomp costume. Anchor it by its feet.
            media.fitted({"enemy", 3}, {x - 17.28f, y + 7, 34.56f, 6}, alpha);
        } else {
            const int costume = defeated ? 6 + std::clamp(static_cast<int>((0.5 - actor.cooldown) * 10), 0, 4) : 2;
            media.sprite({"enemy", costume}, x, y, 0.6f);
        }
    }
    if (game.dragonActive() && game.dragonTransition == 0) {
        const bool fallingPhase = game.dragonPhase == 3;
        media.sprite({"dragon", fallingPhase ? 4 : 1},
                     xMid + static_cast<float>(game.dragon.x), yMid - static_cast<float>(game.dragon.y),
                     fallingPhase ? 0.7f : 1.0f, game.dragonDirection > 0);
    }
    for (const auto& meteor : game.meteors) {
        media.sprite({"dragon", 4}, xMid + static_cast<float>(meteor.x),
                     yMid - static_cast<float>(meteor.y), 0.4f);
    }
    for (const auto& ball : game.fireballs) {
        if (ball.ticksLeft <= 0) continue;
        media.sprite({"fireball", 1}, xMid + static_cast<float>(ball.position.x),
                     yMid - static_cast<float>(ball.position.y), 0.6f, ball.velocity.x < 0);
    }
    const float clearWalk = game.scene == Scene::Clear ? static_cast<float>(game.clearWalkProgress()) : 0;
    const float normalPlayerX = xMid + static_cast<float>(game.player.x);
    const float playerX = normalPlayerX + (viewWidth / 2.0f + 200 - normalPlayerX) * clearWalk;
    const auto playerY = yMid - static_cast<float>(game.player.y);
    const bool small = game.power == Power::Small;
    const auto playerScale = small ? 0.25f : 0.5f;
    if (game.scene == Scene::Death && game.player.y >= game.upper - 210) {
        media.sprite({"transition", static_cast<int>(game.power) + 1}, playerX, playerY - 12, 0.25f);
    } else if (game.scene != Scene::Death && game.scene != Scene::Expired && game.scene != Scene::Pipe &&
               (game.scene == Scene::Clear || game.special() || game.invincible == 0 ||
                static_cast<int>(game.invincible * 30) % 2 == 0)) {
        const bool swimming = game.theme() == 4;
        const float pivotLift = 11.875f * (playerScale / 0.25f) - 1.0f -
                                (game.crouched ? 7.0f : 0.0f);
        const int walk = clearWalk > 0 ? 1 + static_cast<int>(clearWalk * 20) % 5 : 1 + static_cast<int>(game.walkFrame);
        const int stroke = static_cast<int>(game.elapsed * 6) % 2;
        const int bodyFrame = swimming ? 9 + stroke : game.crouched ? 8 :
                              !game.grounded && game.scene != Scene::Clear ? 7 : walk;
        const int faceFrame = swimming ? 10 + stroke : game.crouched ? 9 :
                              !game.grounded && game.scene != Scene::Clear ? 8 : walk + 1;
        const bool flip = game.facing < 0 && clearWalk == 0;
        media.sprite({"player_face", faceFrame}, playerX, playerY - pivotLift, playerScale, flip);
        const int invincibleColor = (1 + static_cast<int>(game.elapsed * 60)) % 40 * 5;
        const int color = game.special() ? invincibleColor : game.power == Power::Full ? -54 : 0;
        media.sprite({"player", bodyFrame}, playerX, playerY - pivotLift, playerScale, flip, color);
    }
    if (game.scene == Scene::WorldEnding || game.scene == Scene::Expired) {
        media.sprite({"world_warning", 1}, viewWidth / 2.0f, height / 2.0f);
        const auto floodY = game.scene == Scene::Expired ? 0.0f :
                            height / 2.0f - static_cast<float>(game.worldFloodHeight());
        media.sprite({"world_flood", 1}, viewWidth / 2.0f, floodY);
        if (touch && game.scene == Scene::WorldEnding) drawTouchControls(media, game.power, layout);
        SDL_RenderPresent(renderer);
        return;
    }
    media.sprite({"hud_day", game.day()}, 240 + layout.hudX, 180 + layout.hudY);
    const float progressX = (game.night() ? 88.4f : 6.8f) + 81.6f * game.clockProgress();
    media.fitted({"hud_day", 5}, {progressX - 6.95f + layout.hudX, 47.02f + layout.hudY, 13.9f, 13.9f});
    const double remaining = game.finalNightSeconds();
    if (remaining >= 0) {
        const int centiseconds = static_cast<int>(std::lround(remaining * 100));
        const auto display = std::to_string(centiseconds / 100) + "." +
                             std::to_string(centiseconds / 10 % 10) + std::to_string(centiseconds % 10);
        for (std::size_t i = 0; i < display.size(); ++i) {
            const char digit = display[i];
            const int costume = digit == '.' ? 11 : digit == '0' ? 10 : digit - '0';
            media.sprite({"hud_digit", costume}, 435 + 20 * static_cast<float>(i), 190);
        }
    }
    if (game.dragonActive()) {
        fill(renderer, {viewWidth / 2.0f - 88, 31, 176, 6}, {20, 10, 30, 220});
        const auto limit = game.dragonPhase == 3 ? 5 : 3;
        fill(renderer, {viewWidth / 2.0f - 88, 31, static_cast<float>(176 * std::clamp(game.dragonHealth / limit, 0.0, 1.0)), 6},
             {215, 61, 70, 255});
    }
    if (drawingToBlur) media.pauseBlur.composite(renderer, game.paused ? nullptr : &pauseButton);
    if (game.paused) {
        fill(renderer, viewport, {10, 15, 31, 108});
        media.menuArt.label(renderer, viewWidth / 2.0f, 105, 30, "Paused");
        drawMenuButtons(media, game, menu, viewWidth);
    } else if (touch && game.scene == Scene::Play) {
        drawTouchControls(media, game.power, layout);
    }
    if (game.scene == Scene::Play && !game.paused) {
        fill(renderer, pauseButton, {10, 15, 31, 120});
        fill(renderer, {pauseButton.x + 15, pauseButton.y + 12, 5, 20}, {255, 255, 255, 255});
        fill(renderer, {pauseButton.x + 24, pauseButton.y + 12, 5, 20}, {255, 255, 255, 255});
    }
    if (game.scene == Scene::Pipe && game.pipeFade() > 0) {
        fill(renderer, viewport, {0, 0, 0, static_cast<Uint8>(255 * game.pipeFade())});
    }
    SDL_RenderPresent(renderer);
}

void updateAudio(Audio& audio, Campaign& game) {
    Key dayTrack, nightTrack;
    float dayGain = 0, nightGain = 0, pitch = 1;
    constexpr float musicVolume = 0.25f;
    if (!game.paused && (game.scene == Scene::Title || game.scene == Scene::Intro)) {
        dayTrack = {"day", 4};
        dayGain = musicVolume;
    } else if (!game.paused && game.scene == Scene::Play) {
        if (game.special()) {
            dayTrack = {"day", 7};
            dayGain = musicVolume;
        } else {
            if (game.day() == 3) pitch = std::exp2(5.0f / 120);
            if (game.dragonActive()) {
                nightTrack = {"night", 6};
                nightGain = musicVolume;
            } else {
                const int headerTrack = game.theme();
                dayTrack = {"day", headerTrack};
                nightTrack = {"night", headerTrack};
                const float darkness = game.darkness();
                const float nightMix = darkness * darkness * (3 - 2 * darkness);
                dayGain = musicVolume * (1 - nightMix);
                nightGain = musicVolume * nightMix;
            }
        }
    }
    audio.loop(audio.dayMusic, dayTrack, dayGain, pitch);
    audio.loop(audio.nightMusic, nightTrack, nightGain, pitch);
    if (audio.sequence && game.scene != Scene::Death && game.scene != Scene::Expired &&
        MIX_TrackPlaying(audio.sequence.get())) MIX_StopTrack(audio.sequence.get(), 0);
    for (const auto sound : game.sounds) {
        switch (sound) {
        case Sound::Jump: audio.play({"player_sound", game.power == Power::Small ? 2 : 3}); break;
        case Sound::NewDay: audio.play({"day_change", game.day() == 3 ? 2 : 1}); break;
        case Sound::PowerUp: audio.play({"power_sound", 2}); break;
        case Sound::PowerDown: audio.play({"power_sound", 1}); break;
        case Sound::Fireball: audio.play({"fireball_sound", 1}); break;
        case Sound::DragonHit: audio.play({"dragon_sound", 2}); break;
        case Sound::Kill:
        case Sound::Stomp: audio.play({"player_sound", 4}); break;
        case Sound::Pipe: audio.play({"pipe_sound", 2}); break;
        case Sound::Death:
        case Sound::WorldHit:
            audio.play({"death_sound", 1});
            audio.playSequence({"death_sound", 3});
            break;
        case Sound::GameOver: audio.playSequence({"game_over_sound", 3}); break;
        case Sound::Clear: audio.play({"goal_sound", 4}); break;
        case Sound::Dragon: audio.play({"dragon_sound", 1}); break;
        case Sound::DragonDefeated: audio.play({"dragon_sound", 2}); break;
        }
    }
    game.sounds.clear();
}

Controls controls(const InputSystem& pads, const Touch& touch, const ScreenLayout& layout) {
    const auto* keys = SDL_GetKeyboardState(nullptr);
    const auto fingers = touch.controls(layout);
    const float move = float(keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D]) -
                       float(keys[SDL_SCANCODE_LEFT] || keys[SDL_SCANCODE_A]);
    const float padMove = pads.gameplayMoveX();
    return {padMove != 0 ? padMove : std::clamp(move + fingers.move, -1.0f, 1.0f),
            keys[SDL_SCANCODE_UP] || keys[SDL_SCANCODE_W] ||
              pads.gameplayJumpHeld() || fingers.jump,
            keys[SDL_SCANCODE_DOWN] || keys[SDL_SCANCODE_S] || pads.gameplayDownHeld() || fingers.down,
            keys[SDL_SCANCODE_X] || keys[SDL_SCANCODE_SPACE] || pads.gameplayFireHeld() || fingers.fire};
}

Levels startupLevels() {
    Levels levels(6);
    for (std::size_t index = 0; index < levels.size(); ++index) {
        auto& level = levels[index];
        level.name = "1-" + std::to_string(index + 1);
        level.theme = 1;
        level.upperTheme = 2;
    }
    // A flat floor and one pipe pair exercise startup without opening the campaign file.
    levels[0].objects = {{{-100, 0}, 1}, {{360, -80}, 16, Point{360, 1160}}, {{360, 1160}, 18}};
    levels[5].theme = 6;
    return levels;
}

int run(const Levels& levels, const fs::path& root, bool smoke) {
    if (ios) SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD) || !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        if (!SDL_WasInit(SDL_INIT_VIDEO)) throw std::runtime_error(SDL_GetError());
        SDL_Log("Audio initialization failed: %s", SDL_GetError());
    }
    Campaign game(levels);
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (ios) flags |= SDL_WINDOW_FULLSCREEN;
    if (smoke) flags |= SDL_WINDOW_HIDDEN;
    const bool created = SDL_CreateWindowAndRenderer("Dorfplatformer 9 Native Edition", width * 2, height * 2, flags, &window, &renderer);
    Owned<SDL_Window, SDL_DestroyWindow> ownedWindow(window, SDL_DestroyWindow);
    Owned<SDL_Renderer, SDL_DestroyRenderer> ownedRenderer(renderer, SDL_DestroyRenderer);
    if (!created || !SDL_SetRenderLogicalPresentation(renderer, width, height, SDL_LOGICAL_PRESENTATION_LETTERBOX)) {
        throw std::runtime_error(SDL_GetError());
    }
    if (!TTF_Init()) throw std::runtime_error(SDL_GetError());
    SDL_SetRenderVSync(renderer, SDL_RENDERER_VSYNC_DISABLED);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    Media media(renderer, nativeGameplay || smoke);
    media.load(root, game, smoke);

    if (smoke) {
        game.collision[1] = {{-100, 100, -18, 0}};
        const auto fireColor = shiftHue(0, 255, 0, 128, -54);
        if (fireColor.r != 255 || fireColor.g >= 110 || fireColor.b != 0 || fireColor.a != 128) return 1;
        if (!media.audio.mixer || media.audio.clips.size() != media.soundCount) return 1;
        // Exercise the iOS render target path at a wide, high-resolution drawable.
        if (!SDL_SetWindowSize(window, 1600, 720) || !SDL_SyncWindow(window)) return 1;
        SDL_FRect presentation{};
        if (!SDL_GetRenderLogicalPresentationRect(renderer, &presentation) ||
            presentation.x != 160 || presentation.y != 0 ||
            presentation.w != 1280 || presentation.h != 720) return 1;
        if (!media.pauseBlur.begin(renderer) || media.pauseBlur.sceneWidth != 1280 ||
            media.pauseBlur.sceneHeight != 720) return 1;
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        fill(renderer, {0, 0, pauseButton.x + 2, height}, {255, 255, 255, 255});
        // At 2x presentation scale, this line occupies exactly one output pixel.
        fill(renderer, {100, 100, 0.5f, 2}, {0, 0, 0, 255});
        media.pauseBlur.composite(renderer, &pauseButton);
        Owned<SDL_Surface, SDL_DestroySurface> blurPixels(
            SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);
        if (!blurPixels || SDL_RenderClipEnabled(renderer)) return 1;
        const int edge = static_cast<int>(pauseButton.x * blurPixels->w / width);
        const int middle = static_cast<int>((pauseButton.y + pauseButton.h / 2) * blurPixels->h / height);
        Uint8 outside = 0, inside = 0;
        if (!SDL_ReadSurfacePixel(blurPixels.get(), edge - 1, middle, &outside, nullptr, nullptr, nullptr) ||
            !SDL_ReadSurfacePixel(blurPixels.get(), edge, middle, &inside, nullptr, nullptr, nullptr) ||
            outside != 255 || inside == 0 || inside == 255) return 1;
        for (int x = 199; x <= 201; ++x) {
            Uint8 red = 0;
            if (!SDL_ReadSurfacePixel(blurPixels.get(), x, 201, &red, nullptr, nullptr, nullptr) ||
                red != (x == 200 ? 0 : 255)) return 1;
        }
        const auto& titleArt = media.images.at({"menu", 1});
        if (titleArt.w != 480 || titleArt.h != 360 || media.menuArt.fontPath.empty()) return 1;
        draw(media, game, {}, false);
        if (media.menuArt.labels.count({80, "Dorfplatformer 9"}) != 1 ||
            media.menuArt.labels.count({40, "Play"}) != 1) return 1;
        if (!SDL_SetWindowSize(window, 1235, 603) || !SDL_SyncWindow(window)) return 1;
        draw(media, game, {}, false);
        if (media.menuArt.labels.count({67, "Dorfplatformer 9"}) != 1 ||
            media.menuArt.labels.count({34, "Play"}) != 1 ||
            media.menuArt.labels.count({80, "Dorfplatformer 9"}) != 0) return 1;
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        media.menuArt.label(renderer, 160, 40, 20, "Play");
        media.menuArt.button(renderer, {420, 24, 60, 32}, {255, 255, 255, 255});
        Owned<SDL_Surface, SDL_DestroySurface> menuPixels(
            SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);
        if (!menuPixels) return 1;
        // Both text and button edges should contain partial coverage on black.
        bool smoothText = false, smoothButton = false;
        for (int y = 0; y < std::min(110, menuPixels->h) && !(smoothText && smoothButton); ++y) {
            for (int x = 0; x < menuPixels->w; ++x) {
                Uint8 red = 0;
                if (SDL_ReadSurfacePixel(menuPixels.get(), x, y, &red, nullptr, nullptr, nullptr) &&
                    red > 0 && red < 255) {
                    (x < menuPixels->w / 2 ? smoothText : smoothButton) = true;
                }
            }
        }
        if (!smoothText || !smoothButton) return 1;
        game.start();
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        drawGlobe(media, game, width);
        Owned<SDL_Surface, SDL_DestroySurface> globePixels(
            SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);
        if (!globePixels) return 1;
        Uint8 blue = 0;
        // The reference scale puts this point in the globe's blue sky.
        if (!SDL_ReadSurfacePixel(globePixels.get(), (width / 2 + 130) * globePixels->w / width,
                                  globePixels->h / 2, nullptr, nullptr, &blue, nullptr) || blue < 200) return 1;
        for (int i = 0; i < 120; ++i) game.tick({});
        if (!game.grounded || game.scene != Scene::Play || game.player.y < -80) return 1;
        const auto x = game.player.x;
        for (int i = 0; i < 8; ++i) game.tick({1, true, false});
        if (game.player.x <= x || game.grounded) return 1;
        draw(media, game, {}, true);
        const int wide = phoneViewWidth(2340, 1080);
        if (wide != 780 || phoneViewWidth(1024, 768) != width ||
            phoneViewWidth(2400, 1080) != 800) return 1;
        if (!SDL_SetWindowSize(window, wide * 2, height * 2) || !SDL_SyncWindow(window) ||
            !SDL_SetRenderLogicalPresentation(renderer, wide, height, SDL_LOGICAL_PRESENTATION_LETTERBOX)) return 1;
        ScreenLayout phoneLayout(wide);
        phoneLayout.applySafeArea({22, 0, wide - 44, height - 12});
        if (phoneLayout.pause.x != wide - 56 - 22 || phoneLayout.left.x != 36) return 1;
        draw(media, game, {}, true, phoneLayout);
        if (media.pauseBlur.sceneWidth != wide * 2 || media.pauseBlur.sceneLogicalWidth != wide ||
            SDL_GetRenderTarget(renderer) != nullptr) return 1;
        if (!SDL_SetRenderLogicalPresentation(renderer, width, height, SDL_LOGICAL_PRESENTATION_LETTERBOX)) return 1;
        // Use the fixture’s two different theme selectors.
        game.start(1);
        game.scene = Scene::Play;
        updateAudio(media.audio, game);
        if (media.audio.dayMusic.current != Key{"day", 1} ||
            media.audio.nightMusic.current != Key{"night", 1} ||
            media.audio.dayMusic.gain <= 0 || media.audio.nightMusic.gain != 0) return 1;
        game.upper = 1100;
        game.worldTime = 70;
        updateAudio(media.audio, game);
        const auto duskDayGain = media.audio.dayMusic.gain;
        const auto duskNightGain = media.audio.nightMusic.gain;
        if (duskDayGain <= 0 || duskNightGain <= 0 ||
            std::abs(duskDayGain + duskNightGain - 0.25f) > 0.001f) return 1;
        game.worldTime = 80;
        updateAudio(media.audio, game);
        if (media.audio.dayMusic.current != Key{"day", 2} ||
            media.audio.nightMusic.current != Key{"night", 2} ||
            media.audio.dayMusic.gain != 0 || media.audio.nightMusic.gain <= 0) return 1;
        game.worldTime = 118;
        updateAudio(media.audio, game);
        if (media.audio.dayMusic.gain <= 0 || media.audio.nightMusic.gain <= 0) return 1;
        game.worldTime = 122;
        updateAudio(media.audio, game);
        if (media.audio.dayMusic.gain != 0.25f || media.audio.nightMusic.gain != 0) return 1;
        game.dragonPhase = 1;
        updateAudio(media.audio, game);
        if (media.audio.nightMusic.current != Key{"night", 6}) return 1;
        game.worldTime = 320;
        if (game.finalNightSeconds() <= 0) return 1;
        draw(media, game, {}, true);
        ScreenLayout insetLayout;
        insetLayout.applySafeArea({28, 6, 580, 330});
        if (insetLayout.pause.x != pauseButton.x - 32 || insetLayout.pause.y != pauseButton.y + 6 ||
            insetLayout.left.x != leftButton.x + 28 || insetLayout.jump.y != jumpButton.y - 24) return 1;
        Touch touchControls;
        touchControls.points.emplace(1, SDL_FPoint{insetLayout.left.x + 4, insetLayout.left.y + 4});
        touchControls.points.emplace(2, SDL_FPoint{insetLayout.jump.x + 4, insetLayout.jump.y + 4});
        touchControls.points.emplace(3, SDL_FPoint{insetLayout.fire.x + 4, insetLayout.fire.y + 4});
        const auto pressed = touchControls.controls(insetLayout);
        if (pressed.move != -1 || !pressed.jump || !pressed.fire || pressed.down) return 1;
        game.start(5);
        game.scene = Scene::Play;
        game.player = {9200, 110};
        if (game.backdropIndex() != 6) return 1;
        game.upper = 1100;
        if (game.backdropIndex() != 2) return 1;
        game.upper = 0;
        game.dragonPhase = 3;
        game.power = Power::Full;
        game.dragonHealth = 5;
        game.dragon = {9295, 250};
        for (int tick = 0; tick < 31; ++tick) game.tick({});
        if (game.backdropIndex() != 7 || game.meteors.empty() ||
            game.meteors.front().y >= 170 || game.dragon.y >= 170) return 1;
        draw(media, game, {}, false);
        Campaign menuGame(levels);
        MenuState testMenu;
        const auto titleButtons = testMenu.buttons(menuGame);
        menuGame.levelIndex = 5;
        menuGame.power = Power::Full;
        menuGame.worldTime = 300;
        if (titleButtons.size() != 2 || !testMenu.activate(menuGame, titleButtons[0]) ||
            menuGame.scene != Scene::Intro || menuGame.levelIndex != 0 ||
            menuGame.power != Power::Small || menuGame.day() != 1 || menuGame.night()) return 1;
        menuGame.paused = true;
        auto pauseButtons = testMenu.buttons(menuGame);
        if (!testMenu.activate(menuGame, pauseButtons[0]) || menuGame.paused) return 1;
        if (testMenu.activate(menuGame, titleButtons.back())) return 1;
        game.paused = true;
        game.scene = Scene::Play;
        draw(media, game, {}, false);
        if (!media.pauseBlur.layers.back() || SDL_GetRenderTarget(renderer) != nullptr) return 1;
        game.paused = false;
        game.scene = Scene::Death;
        draw(media, game, {}, false);
        game.scene = Scene::WorldEnding;
        draw(media, game, {}, true);
        game.scene = Scene::Expired;
        game.elapsed = Campaign::worldEchoSeconds + 1;
        draw(media, game, {}, false);
        game.scene = Scene::Ending;
        game.elapsed = Campaign::endingFadeSeconds / 2;
        draw(media, game, {}, false);
        game.start();
        game.scene = Scene::Play;
        const auto& map = game.level().objects;
        const auto entrance = std::find_if(map.begin(), map.end(), [](const Object& object) {
            return object.type == 16 && object.position.y < 400;
        });
        if (entrance == map.end() || !entrance->pipeTarget || game.collision[16].empty() || game.collision[18].empty()) return 1;
        double pipeLip = 0;
        for (const auto& box : game.collision[16]) {
            if (box.left <= 0 && box.right >= 0) pipeLip = std::max(pipeLip, box.top);
        }
        const auto& redPipe = media.images.at({"tile", 16});
        if (std::abs(pipeLip - (redPipe.y * 0.5 + redPipeYOffset)) > 0.01) return 1;
        const auto solidAt = [&](double x, double y) {
            return std::any_of(game.collision[16].begin(), game.collision[16].end(),
                [&](const Box& box) {
                    return x > box.left && x < box.right && y > box.bottom && y < box.top;
                });
        };
        if (!solidAt(-35, pipeLip - 2) || !solidAt(35, pipeLip - 2) ||
            !solidAt(0, pipeLip - 35) || solidAt(30, pipeLip - 35)) return 1;
        game.player = {entrance->position.x, entrance->position.y + pipeLip};
        game.tick({0, false, true});
        if (game.scene != Scene::Pipe) return 1;
        for (int i = 0; i < 74; ++i) game.tick({});
        if (game.scene != Scene::Pipe || game.player.x != entrance->pipeTarget->x ||
            game.pipeSpriteY() >= game.player.y) return 1;
        draw(media, game, {}, false);
        Levels damageLevels = levels;
        damageLevels[0].objects = {{{0, 0}, 15}, {{0, 0}, 1}};
        Campaign wounded(damageLevels);
        wounded.collision = game.collision;
        wounded.collision[1] = {{-36, 36, -18, 0}};
        wounded.start();
        wounded.scene = Scene::Play;
        wounded.power = Power::Full;
        const auto hit = [&]() {
            wounded.invincible = 0;
            wounded.player = wounded.actors.front().position;
            wounded.velocity = {};
            wounded.tick({});
        };
        hit();
        if (wounded.power != Power::Big) return 1;
        draw(media, wounded, {}, true);
        hit();
        if (wounded.power != Power::Small) return 1;
        draw(media, wounded, {}, true);
        hit();
        if (wounded.scene != Scene::Death) return 1;
        updateAudio(media.audio, wounded);
        auto* echo = media.audio.get({"death_sound", 3});
        if (!echo || !media.audio.sequence || MIX_GetTrackAudio(media.audio.sequence.get()) != echo ||
            MIX_AudioFramesToMS(echo, MIX_GetAudioDuration(echo)) < 8500) return 1;
        draw(media, wounded, {}, true);
        for (int i = 0; i < 520; ++i) wounded.tick({});
        if (wounded.scene != Scene::Play) return 1;
        draw(media, wounded, {}, true);
        if (!media.missingImages.empty()) return 1;

        // A package missing a death frame must still render the player.
        auto deathImage = media.images.extract({"transition", 1});
        if (deathImage.empty() || media.findImage({"transition", 1}) != media.findImage({"player", 1})) return 1;
        media.images.insert(std::move(deathImage));
        return 0;
    }

    MenuState menu;
    InputSystem pads;
    pads.scanConnected();
    Touch touch;
    touch.visible = mobile;
    int viewWidth = width;
    bool running = true;
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    auto previous = SDL_GetTicksNS();
    SimulationClock simulation;
    while (running) {
        const auto frameStart = SDL_GetTicksNS();
        if (mobile) {
            SDL_PumpEvents();
            int pixelWidth = 0, pixelHeight = 0;
            if (SDL_GetRenderOutputSize(renderer, &pixelWidth, &pixelHeight)) {
                const int nextWidth = phoneViewWidth(pixelWidth, pixelHeight);
                if (nextWidth != viewWidth &&
                    SDL_SetRenderLogicalPresentation(renderer, nextWidth, height, SDL_LOGICAL_PRESENTATION_LETTERBOX)) {
                    viewWidth = nextWidth;
                    touch.points.clear();
                }
            }
        }
        ScreenLayout layout(viewWidth);
        SDL_Rect safe{};
        if (mobile && SDL_GetRenderSafeArea(renderer, &safe)) layout.applySafeArea(safe);
        SDL_Event event;
        while (running && SDL_PollEvent(&event)) {
            pads.handleEvent(event);
            touch.handle(event, renderer);
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
                break;
            }
            if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
                touch.points.clear();
                if (game.scene == Scene::Play) game.paused = true;
            }
            const bool keyDown = event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat;
            const auto key = keyDown ? event.key.scancode : SDL_SCANCODE_UNKNOWN;
            const bool accept = key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_SPACE ||
                                InputSystem::isAcceptEvent(event);
            const bool padDown = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
            const bool cancel = key == SDL_SCANCODE_ESCAPE ||
                                (padDown && event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST);
            SDL_FPoint pointer{};
            bool pointerDown = false;
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT) {
                pointerDown = SDL_RenderCoordinatesFromWindow(renderer, event.button.x, event.button.y,
                                                              &pointer.x, &pointer.y);
            } else if (event.type == SDL_EVENT_FINGER_DOWN) {
                pointer = touch.points.at(event.tfinger.fingerID);
                pointerDown = true;
            }
            const auto buttons = menu.buttons(game, viewWidth);
            if (!buttons.empty()) {
                if (game.scene == Scene::Title && event.type == SDL_EVENT_MOUSE_MOTION) {
                    if (SDL_RenderCoordinatesFromWindow(renderer, event.motion.x, event.motion.y,
                                                        &pointer.x, &pointer.y)) {
                        for (std::size_t i = 0; i < buttons.size(); ++i) {
                            if (SDL_PointInRectFloat(&pointer, &buttons[i].rect)) menu.focus = static_cast<int>(i);
                        }
                    }
                } else if (cancel || (game.paused && InputSystem::isPauseToggleEvent(event))) {
                    if (game.paused) {
                        game.paused = false;
                        menu.focus = 0;
                    }
                } else if (game.paused && key == SDL_SCANCODE_M) {
                    menu.activate(game, {{}, "", MenuAction::Title});
                } else if (pointerDown) {
                    const auto hit = std::find_if(buttons.begin(), buttons.end(), [&](const MenuButton& button) {
                        return SDL_PointInRectFloat(&pointer, &button.rect);
                    });
                    if (hit != buttons.end()) {
                        running = menu.activate(game, *hit);
                        touch.points.clear();
                    }
                } else if (accept) {
                    running = menu.activate(game, buttons.at(menu.focus));
                    touch.points.clear();
                } else if (key == SDL_SCANCODE_LEFT || key == SDL_SCANCODE_UP ||
                           (padDown && (event.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_LEFT ||
                                        event.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP))) {
                    menu.navigate(buttons, -1);
                } else if (key == SDL_SCANCODE_RIGHT || key == SDL_SCANCODE_DOWN || key == SDL_SCANCODE_TAB ||
                           (padDown && (event.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ||
                                        event.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN))) {
                    menu.navigate(buttons, 1);
                }
            } else if ((game.scene == Scene::Play || game.scene == Scene::Intro) &&
                       (key == SDL_SCANCODE_ESCAPE || InputSystem::isPauseToggleEvent(event) ||
                        (game.scene == Scene::Play && pointerDown && SDL_PointInRectFloat(&pointer, &layout.pause)))) {
                game.paused = true;
                menu.focus = 0;
                touch.points.clear();
            }
        }
        const auto now = SDL_GetTicksNS();
        const auto ticks = simulation.advance(now - previous);
        previous = now;
        const auto held = controls(pads, touch, layout);
        for (unsigned tick = 0; tick < ticks; ++tick) {
            const auto before = game.scene;
            game.tick(held);
            if (before != Scene::Title && game.scene == Scene::Title) menu.focus = 0;
        }
        updateAudio(media.audio, game);
        draw(media, game, menu, touch.visible, layout);
        const auto spent = SDL_GetTicksNS() - frameStart;
        const auto budget = frameBudget(game.scene == Scene::Death ? 60 : 30);
        if (spent < budget) SDL_DelayNS(budget - spent);
    }
    return 0;
}
}

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == "--version") {
            std::cout << "Dorfplatformer 9 Native Edition " << gameVersion << '\n';
            return 0;
        }
        const bool check = argc > 1 && std::string_view(argv[1]) == "--check";
        const bool smoke = argc > 1 && std::string_view(argv[1]) == "--smoke";
        const int pathArg = check || smoke ? 2 : 1;
#if defined(SDL_PLATFORM_ANDROID)
        // Android's asset manager resolves paths relative to the APK asset directory.
        const fs::path defaultRoot = "assets";
#else
        const char* base = SDL_GetBasePath();
        const fs::path defaultRoot = (base ? fs::path(base) : fs::current_path()) / "assets";
#endif
        const fs::path root = argc > pathArg ? fs::path(argv[pathArg]) : defaultRoot;
        const auto levels = smoke ? startupLevels() : loadLevels(root / "levels.txt");
        if (check) return checkCampaign(levels) ? 0 : 1;
        const auto result = run(levels, root, smoke);
        TTF_Quit();
        SDL_Quit();
        return result;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        TTF_Quit();
        SDL_Quit();
        return 1;
    }
}

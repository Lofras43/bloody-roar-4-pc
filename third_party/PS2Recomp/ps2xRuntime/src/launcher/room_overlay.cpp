#include "Words.h"
#include "room_overlay.h"

#include "HostPicture.h"
#include "NetSession.h"
#include "launcher_internal.h"

#include "raylib.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace
{
    using Words::tr;
    using namespace launcher;
    using Clock = std::chrono::steady_clock;

    constexpr Color kBone{240, 230, 216, 255}, kDim{190, 176, 168, 255}, kBlood{178, 20, 32, 255}, kAmber{255, 176, 72, 255}, kNight{13, 9, 11, 255};

    double since(Clock::time_point when) { return std::chrono::duration<double>(Clock::now() - when).count(); }

    class RoomOverlay
    {
    public:
        // `picture` is where the game's frame is on the window. Laid out as if it were 640 by 480.
        void draw(Rectangle picture)
        {
            const NetSession::Status now = NetSession::status();
            if (!now.online || NetSession::people().empty())
                return;
            m_at = picture;
            m_unit = picture.height / 480.0f;
            prepare();
            if (now.decided != m_decided)
            {
                m_decided = now.decided;
                m_decidedAt = Clock::now();
                if (now.winner >= 0)
                    startVictory();
            }
            if (now.left != m_left)
            {
                m_left = now.left;
                m_leftAt = Clock::now();
            }
            const bool banner = m_decided > 0 && since(m_decidedAt) < 6.0;
            if (now.fighting && !m_fighting)
                m_fightingAt = Clock::now();
            m_fighting = now.fighting;
            if (banner)
                result(now);
            else if (now.fighting)
                fighters(now);
            else
                seats(now);
            if (m_left > 0 && since(m_leftAt) < 5.0 && now.lastLeft >= 0)
                centred(NetSession::people()[static_cast<size_t>(now.lastLeft)].name + tr(" salió de la sala"), 320.0f, 400.0f, 20.0f, kAmber, true);
            victory(now);
        }

    private:
        const std::string &name(int k) const
        {
            static const std::string nobody = tr("Jugador");
            const auto &people = NetSession::people();
            return k >= 0 && k < static_cast<int>(people.size()) && !people[static_cast<size_t>(k)].name.empty() ? people[static_cast<size_t>(k)].name : nobody;
        }

        void prepare()
        {
            if (!m_portraits.empty())
                return;
            for (const NetSession::Player &p : NetSession::people())
            {
                Texture2D picture{};
                if (p.portrait.size() == static_cast<size_t>(NetSession::kPortrait) * NetSession::kPortrait * 3u)
                {
                    const Image image{const_cast<uint8_t *>(p.portrait.data()), NetSession::kPortrait, NetSession::kPortrait, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8};
                    picture = LoadTextureFromImage(image);
                    SetTextureFilter(picture, TEXTURE_FILTER_BILINEAR);
                }
                m_portraits.push_back(picture);
            }
        }

        const Font &font(float size)
        {
            const int pixels = std::max(8, static_cast<int>(std::lround(size * 1.2f * m_unit)));
            if (m_fonts.size() > 24u && !m_fonts.contains(pixels)) // the window was resized many times
            {
                for (auto &f : m_fonts)
                    UnloadFont(f.second);
                m_fonts.clear();
            }
            Font &f = m_fonts[pixels];
            if (f.texture.id == 0)
            {
                std::vector<int> letters;
                for (int c = 32; c < 127; ++c)
                    letters.push_back(c);
                for (int c = 0xA1; c <= 0xFF; ++c)
                    letters.push_back(c);
                f = LoadFontFromMemory(".ttf", kLabelFont, kLabelFontSize, pixels, letters.data(), static_cast<int>(letters.size()));
                SetTextureFilter(f.texture, TEXTURE_FILTER_BILINEAR);
            }
            return f;
        }
        float measure(const std::string &text, float size)
        {
            const Font &f = font(size);
            return MeasureTextEx(f, text.c_str(), static_cast<float>(f.baseSize), 0.4f * m_unit).x / m_unit;
        }
        Vector2 at(float x, float y) const { return {std::round(m_at.x + (x - 320.0f) * m_unit + m_at.width * 0.5f), std::round(m_at.y + y * m_unit)}; }
        void write(const std::string &text, float x, float y, float size, Color color)
        {
            const Font &f = font(size);
            const Vector2 p = at(x, y);
            const float edge = std::max(1.0f, m_unit);
            DrawTextEx(f, text.c_str(), {p.x + edge, p.y + edge}, static_cast<float>(f.baseSize), 0.4f * m_unit, Fade(BLACK, 0.85f * static_cast<float>(color.a) / 255.0f));
            DrawTextEx(f, text.c_str(), p, static_cast<float>(f.baseSize), 0.4f * m_unit, color);
        }
        void box(float x, float y, float w, float h, Color color)
        {
            const Vector2 p = at(x, y);
            DrawRectangleV(p, {w * m_unit, h * m_unit}, color);
        }
        void centred(const std::string &text, float x, float y, float size, Color color, bool backed = false)
        {
            const float width = measure(text, size);
            if (backed)
                box(x - width * 0.5f - 10.0f, y - 2.0f, width + 20.0f, size * 1.2f + 4.0f, Fade(kNight, 0.72f));
            write(text, x - width * 0.5f, y, size, color);
        }
        void portrait(int k, float x, float y, float size, Color border)
        {
            const float edge = size > 60.0f ? 3.0f : 1.5f;
            box(x - edge, y - edge, size + edge * 2.0f, size + edge * 2.0f, border);
            if (k < 0 || k >= static_cast<int>(m_portraits.size()) || m_portraits[static_cast<size_t>(k)].id == 0)
                return;
            const Texture2D &t = m_portraits[static_cast<size_t>(k)];
            const Vector2 p = at(x, y);
            DrawTexturePro(t, {0.0f, 0.0f, static_cast<float>(t.width), static_cast<float>(t.height)}, {p.x, p.y, size * m_unit, size * m_unit}, {}, 0.0f, Fade(WHITE, static_cast<float>(border.a) / 255.0f));
        }

        // Under the names of the characters.
        void fighters(const NetSession::Status &now)
        {
            const float shown = std::clamp(static_cast<float>(since(m_fightingAt)) * 2.0f, 0.0f, 1.0f);
            constexpr float kSize = 26.0f, kY = 105.0f, kText = 17.0f;
            for (size_t seat = 0; seat < 2u; ++seat)
            {
                const int k = now.seats[seat];
                if (k < 0)
                    continue;
                const std::string wins = std::to_string(now.wins[static_cast<size_t>(k)]);
                const Color edge = Fade(seat == 0u ? kBlood : kAmber, shown), text = Fade(k == now.me ? kAmber : kBone, shown);
                const float wide = measure(name(k), kText), score = measure(wins, kText);
                if (seat == 0u)
                {
                    portrait(k, 18.0f, kY, kSize, edge);
                    write(name(k), 18.0f + kSize + 8.0f, kY + 2.0f, kText, text);
                    write(wins, 18.0f + kSize + 8.0f + wide + 8.0f, kY + 2.0f, kText, Fade(kDim, shown));
                }
                else
                {
                    portrait(k, 640.0f - 18.0f - kSize, kY, kSize, edge);
                    write(name(k), 640.0f - 18.0f - kSize - 8.0f - wide, kY + 2.0f, kText, text);
                    write(wins, 640.0f - 18.0f - kSize - 8.0f - wide - 8.0f - score, kY + 2.0f, kText, Fade(kDim, shown));
                }
            }
            const std::string turn = waiting(now);
            if (!turn.empty())
                centred(turn, 320.0f, 452.0f, 15.0f, Fade(kDim, shown), true);
        }

        // For one who only watches.
        std::string waiting(const NetSession::Status &now) const
        {
            const auto it = std::find(now.line.begin(), now.line.end(), now.me);
            if (it == now.line.end())
                return {};
            const auto before = it - now.line.begin();
            return before == 0 ? tr("Estás mirando. Tu turno es el siguiente") : tr("Estás mirando. Antes que tú: ") + std::to_string(before);
        }

        // Outside the fights: who has the controls, so nobody wonders why theirs do nothing.
        void seats(const NetSession::Status &now)
        {
            std::string text = tr("Controles: ") + name(now.seats[0]);
            if (now.seats[1] >= 0)
                text += tr(" y ") + name(now.seats[1]);
            if (!now.line.empty())
                text += "    " + tr("Sigue: ") + name(now.line.front());
            const bool mine = now.seats[0] == now.me || now.seats[1] == now.me;
            centred(text, 320.0f, 454.0f, 15.0f, mine ? kAmber : kDim, true);
        }

        void result(const NetSession::Status &now)
        {
            const float t = static_cast<float>(since(m_decidedAt));
            const float shown = std::clamp(std::min(t * 3.0f, (6.0f - t) * 2.0f), 0.0f, 1.0f), slide = (1.0f - shown) * 40.0f;
            const float top = 352.0f + slide;
            box(0.0f, top, 640.0f, 100.0f, Fade(kNight, 0.84f * shown));
            box(0.0f, top, 640.0f, 3.0f, Fade(kBlood, shown));
            if (now.winner < 0)
            {
                centred(tr("Empate"), 320.0f, top + 30.0f, 32.0f, Fade(kBone, shown));
                return;
            }
            portrait(now.winner, 24.0f, top + 14.0f, 74.0f, Fade(kAmber, shown));
            write(tr("¡Ganó ") + name(now.winner) + "!", 116.0f, top + 8.0f, 32.0f, Fade(kAmber, shown));
            std::string line = name(now.winner) + "  " + std::to_string(now.wins[static_cast<size_t>(now.winner)]);
            if (now.loser >= 0)
                line += " - " + std::to_string(now.wins[static_cast<size_t>(now.loser)]) + "  " + name(now.loser);
            if (now.streak > 1)
                line += "     " + tr("Racha: ") + std::to_string(now.streak);
            write(line, 116.0f, top + 47.0f, 18.0f, Fade(kBone, shown));
            const int next = now.seats[0] == now.winner ? now.seats[1] : now.seats[0];
            if (next >= 0 && next != now.loser)
                write(next == now.me ? tr("¡Te toca! Elige a tu personaje") : tr("Entra ") + name(next), 116.0f, top + 72.0f, 16.0f, Fade(next == now.me ? kAmber : kDim, shown));
        }

        // ---- The tune ----

        void startVictory()
        {
            const char *wanted = std::getenv("PS2X_ROOM_MUSIC");
            if ((wanted && *wanted == '0') || !IsAudioDeviceReady())
                return;
            if (!IsMusicValid(m_music))
            {
                SetAudioStreamBufferSizeDefault(16384);
                const Media tune = victoryMusic();
                m_music = LoadMusicStreamFromMemory(".ogg", tune.data, static_cast<int>(tune.size));
                SetAudioStreamBufferSizeDefault(0);
                if (!IsMusicValid(m_music))
                    return;
                m_music.looping = false;
            }
            StopMusicStream(m_music);
            SeekMusicStream(m_music, 0.0f);
            PlayMusicStream(m_music);
            m_playing = true;
            m_volume = 0.75f;
            m_last = Clock::now();
        }
        // Over by itself, or when the next fight begins.
        void victory(const NetSession::Status &now)
        {
            if (!m_playing)
                return;
            const float step = static_cast<float>(since(m_last));
            m_last = Clock::now();
            const double t = since(m_decidedAt);
            if (t > 14.0 || (now.fighting && t > 8.0))
                m_volume -= step * 0.35f;
            if (m_volume <= 0.0f || !IsMusicStreamPlaying(m_music))
            {
                StopMusicStream(m_music);
                m_playing = false;
                return;
            }
            SetMusicVolume(m_music, m_volume);
            UpdateMusicStream(m_music);
        }

        Rectangle m_at{};
        float m_unit = 1.0f;
        std::vector<Texture2D> m_portraits;
        std::map<int, Font> m_fonts;
        int m_decided = 0, m_left = 0;
        bool m_fighting = false, m_playing = false;
        Clock::time_point m_decidedAt{}, m_leftAt{}, m_fightingAt{}, m_last{};
        Music m_music{};
        float m_volume = 0.0f;
    };
}

void InstallRoomOverlay()
{
    static RoomOverlay overlay; // lives as long as the window
    HostPicture::s_room = [](Rectangle picture) { overlay.draw(picture); };
}

#include "HostPicture.h"
#include "NetSession.h"
#include "Replay.h"
#include "Words.h"
#include "gs/texture_hd.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace
{
    const char *const kFragment = R"(#version 330
in vec2 fragTexCoord;
uniform sampler2D texture0;
uniform vec2 uSource;   // pixels of the frame
uniform float uShown;   // height it is shown at
uniform float uGamma;
uniform int uFilter;
uniform int uSmooth;
out vec4 finalColor;

const vec3 kLuma = vec3(0.299, 0.587, 0.114);

vec3 at(vec2 uv) { return texture(texture0, clamp(uv, vec2(0.0), vec2(1.0))).rgb; }

// Steps along the edges of what is drawn, blended away (after FXAA by Timothy Lottes).
vec3 smoothed(vec2 uv)
{
    vec2 px = 1.0 / uSource;
    vec3 m = at(uv);
    float nw = dot(at(uv + vec2(-px.x, -px.y)), kLuma), ne = dot(at(uv + vec2(px.x, -px.y)), kLuma);
    float sw = dot(at(uv + vec2(-px.x, px.y)), kLuma), se = dot(at(uv + px), kLuma), here = dot(m, kLuma);
    float low = min(here, min(min(nw, ne), min(sw, se))), high = max(here, max(max(nw, ne), max(sw, se)));
    if (high - low < max(0.045, high * 0.12))
        return m;
    vec2 along = vec2((sw + se) - (nw + ne), (nw + sw) - (ne + se));
    float reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);
    along = clamp(along / (min(abs(along.x), abs(along.y)) + reduce), -8.0, 8.0) * px;
    vec3 near = 0.5 * (at(uv + along * (1.0 / 3.0 - 0.5)) + at(uv + along * (2.0 / 3.0 - 0.5)));
    vec3 far = near * 0.5 + 0.25 * (at(uv - along * 0.5) + at(uv + along * 0.5));
    float light = dot(far, kLuma);
    return light < low || light > high ? near : far;
}

void main()
{
    vec2 uv = fragTexCoord;
    // One pixel of the PS2, whatever the frame's resolution.
    vec2 dot1 = vec2(1.0 / 640.0, 1.0 / 448.0);
    vec3 c = uSmooth != 0 ? smoothed(uv) : at(uv);
    if (uFilter == 1)
    {
        // Crisper edges, a soft glow around lights, more colour.
        vec2 px = 1.0 / uSource;
        vec3 around = (at(uv + vec2(px.x, 0.0)) + at(uv - vec2(px.x, 0.0)) + at(uv + vec2(0.0, px.y)) + at(uv - vec2(0.0, px.y))) * 0.25;
        c = clamp(c + clamp((c - around) * 0.55, -0.08, 0.08), 0.0, 1.0);
        vec3 glow = vec3(0.0);
        float total = 0.0;
        for (int i = 0; i < 16; ++i)
        {
            float a = float(i) * 2.39996, r = sqrt((float(i) + 0.5) / 16.0);
            float w = 1.0 - 0.6 * r;
            glow += max(at(uv + vec2(cos(a), sin(a)) * r * 13.0 * dot1) - 0.62, 0.0) * w;
            total += w;
        }
        c += glow / total * 0.75;
        c = mix(vec3(dot(c, kLuma)), c, 1.18);
        c = clamp(c, 0.0, 1.0);
        c = mix(c, c * c * (3.0 - 2.0 * c), 0.10);
    }
    c = pow(clamp(c, 0.0, 1.0), vec3(1.0 / uGamma));
    if (uFilter == 2)
    {
        // The lines and the slight spill of a tube, made up for in brightness.
        vec3 spill = (at(uv + vec2(dot1.x, 0.0)) + at(uv - vec2(dot1.x, 0.0))) * 0.5;
        c = mix(c, pow(spill, vec3(1.0 / uGamma)), 0.28);
        float light = dot(c, kLuma);
        float line = 0.5 - 0.5 * cos(uv.y * 448.0 * 6.2831853);
        // Too few rows on screen for lines to be drawn without a pattern of their own.
        float depth = 0.42 * clamp((uShown / 448.0 - 1.4) / 0.8, 0.0, 1.0);
        c *= mix(1.0 - depth, 1.0 + depth * 0.45, mix(line, 1.0, light * 0.35));
        int column = int(gl_FragCoord.x) % 3;
        vec3 mask = vec3(0.93);
        mask[column] = 1.12;
        c *= mask;
        vec2 edge = uv * (1.0 - uv);
        c *= 1.0 + 0.14 * clamp(pow(edge.x * edge.y * 16.0, 0.3), 0.0, 1.0);
    }
    finalColor = vec4(clamp(c, 0.0, 1.0), 1.0);
}
)";

    int setting(const char *name, int low, int high, int fallback)
    {
        const char *value = std::getenv(name);
        return value && *value ? std::clamp(std::atoi(value), low, high) : fallback;
    }
    const char *const kFilters[3] = {"Original", "Vivo", "TV antigua"};
}

void HostPicture::start()
{
    m_brightness = setting("PS2X_BRIGHTNESS", 0, 10, 0);
    m_filter = setting("PS2X_FILTER", 0, 2, 0);
    m_counter = setting("PS2X_SHOW_FPS", 0, 1, 0) != 0;
    m_smooth = setting("PS2X_SMOOTH", 0, 1, 0);
    m_shader = LoadShaderFromMemory(nullptr, kFragment);
    m_uSource = GetShaderLocation(m_shader, "uSource");
    m_uShown = GetShaderLocation(m_shader, "uShown");
    m_uGamma = GetShaderLocation(m_shader, "uGamma");
    m_uFilter = GetShaderLocation(m_shader, "uFilter");
    m_uSmooth = GetShaderLocation(m_shader, "uSmooth");
    m_since = std::chrono::steady_clock::now();
}

void HostPicture::stop()
{
    if (m_shader.id != 0)
        UnloadShader(m_shader);
    m_shader = {};
}

void HostPicture::announce(std::string text)
{
    m_message = Words::tr(text);
    m_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1800);
}

void HostPicture::keep(const char *name, int value) const
{
    const char *path = std::getenv("PS2X_SETTINGS_FILE");
    if (!path || !*path)
        return;
    const std::string key = std::string(name) + "=";
    std::vector<std::string> lines;
    {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);)
            if (line.rfind(key, 0) != 0)
                lines.push_back(line);
    }
    std::ofstream out(path, std::ios::trunc);
    for (const std::string &line : lines)
        out << line << "\n";
    out << key << value << "\n";
}

void HostPicture::update(uint64_t vsyncTick)
{
    // Whoever's buttons stop working sees why, and the log tells when.
    for (int i = 0; i < 4; ++i)
    {
        const char *found = IsGamepadAvailable(i) ? GetGamepadName(i) : nullptr;
        const std::string name = IsGamepadAvailable(i) ? (found && *found ? found : "?") : "";
        if (name == m_gamepads[i])
            continue;
        std::fprintf(stderr, "[mando] blank %llu: %d %s%s\n", static_cast<unsigned long long>(vsyncTick), i, name.empty() ? "desconectado: " : "conectado: ", name.empty() ? m_gamepads[i].c_str() : name.c_str());
        if (vsyncTick > 300u || name.empty())
            announce(name.empty() ? "Mando desconectado" : "Mando conectado");
        m_gamepads[i] = name;
    }
    if (IsKeyPressed(KEY_F3))
    {
        m_brightness = (m_brightness + 1) % 11;
        announce(Words::tr("Brillo") + " " + std::to_string(m_brightness) + Words::tr(" de 10"));
        keep("brillo", m_brightness);
    }
    if (IsKeyPressed(KEY_F4))
    {
        m_filter = (m_filter + 1) % 3;
        announce(Words::tr("Filtro") + ": " + Words::tr(kFilters[m_filter]));
        keep("filtro", m_filter);
    }
    if (IsKeyPressed(KEY_F6))
    {
        const bool on = !TextureHd::s_on.load();
        TextureHd::s_on = on;
        announce(on ? "Texturas HD" : "Texturas originales");
        keep("texturas_hd", on ? 1 : 0);
    }
    if (IsKeyPressed(KEY_F7))
    {
        m_smooth = 1 - m_smooth;
        announce(m_smooth ? "Bordes suaves" : "Bordes sin suavizar");
        keep("bordes_suaves", m_smooth);
    }
    if (const bool quiet = Replay::skipping(); quiet != m_quiet)
    {
        m_quiet = quiet;
        SetMasterVolume(quiet ? 0.0f : 1.0f);
    }
    if (IsKeyPressed(KEY_F8))
        Replay::next();
    if (IsKeyPressed(KEY_F5))
    {
        m_counter = !m_counter;
        keep("contador_fps", m_counter ? 1 : 0);
    }
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - m_since).count();
    if (elapsed >= 0.5)
    {
        const double rate = static_cast<double>(vsyncTick - m_tick) / elapsed;
        // Half a second holds 30 frames give or take one: smooth that, but not a real drop.
        m_rate = std::fabs(rate - m_rate) > 6.0 ? rate : m_rate * 0.6 + rate * 0.4;
        m_since = now;
        m_tick = vsyncTick;
    }
}

void HostPicture::begin(float sourceWidth, float sourceHeight, float shownHeight)
{
    m_active = m_shader.id != 0 && (m_brightness != 0 || m_filter != 0 || m_smooth != 0);
    if (!m_active)
        return;
    const float source[2] = {sourceWidth, sourceHeight};
    const float gamma = 1.0f + 0.1f * static_cast<float>(m_brightness);
    SetShaderValue(m_shader, m_uSource, source, SHADER_UNIFORM_VEC2);
    SetShaderValue(m_shader, m_uShown, &shownHeight, SHADER_UNIFORM_FLOAT);
    SetShaderValue(m_shader, m_uGamma, &gamma, SHADER_UNIFORM_FLOAT);
    SetShaderValue(m_shader, m_uFilter, &m_filter, SHADER_UNIFORM_INT);
    SetShaderValue(m_shader, m_uSmooth, &m_smooth, SHADER_UNIFORM_INT);
    BeginShaderMode(m_shader);
}

void HostPicture::end()
{
    if (m_active)
        EndShaderMode();
}

void HostPicture::overlay() const
{
    const int size = std::max(20, GetScreenHeight() / 480 * 10 + 10);
    const int margin = size / 2;
    auto text = [&](const char *what, int x, int y, Color color)
    {
        const int width = MeasureText(what, size);
        DrawRectangle(x - margin / 2, y - margin / 3, width + margin, size + margin * 2 / 3, Color{0, 0, 0, 150});
        DrawText(what, x, y, size, color);
    };
    if (m_counter)
    {
        char rate[32];
        const NetSession::Status net = NetSession::status();
        if (net.online && !net.lost)
            std::snprintf(rate, sizeof(rate), "%d ms   %d FPS", net.ping, static_cast<int>(std::lround(m_rate)));
        else
            std::snprintf(rate, sizeof(rate), "%d FPS", static_cast<int>(std::lround(m_rate)));
        // Where the game keeps nothing of its own.
        text(rate, GetScreenWidth() - MeasureText(rate, size) - margin, GetScreenHeight() - size - margin, m_rate < 57.0 ? Color{255, 176, 72, 255} : Color{170, 240, 150, 255});
    }
    const NetSession::Status net = NetSession::status();
    if (net.online && s_room)
    {
        const float height = std::min(static_cast<float>(GetScreenHeight()), static_cast<float>(GetScreenWidth()) * 0.75f), width = height / 0.75f;
        s_room({(static_cast<float>(GetScreenWidth()) - width) * 0.5f, (static_cast<float>(GetScreenHeight()) - height) * 0.5f, width, height});
    }
    if (const Replay::Status seen = Replay::status(); seen.playing)
    {
        const std::string which = seen.fight >= 0 && seen.fights > 0 ? Words::tr("Pelea") + " " + std::to_string(seen.fight + 1) + Words::tr(" de ") + std::to_string(seen.fights) : "";
        if (seen.skipping)
        {
            // Nothing is drawn on the way there.
            DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Color{12, 10, 14, 255});
            const std::string going = Words::tr("Buscando la pelea...") + (which.empty() ? "" : "   " + which);
            const int wide = GetScreenWidth() / 2, x = GetScreenWidth() / 4, y = GetScreenHeight() / 2;
            DrawText(going.c_str(), (GetScreenWidth() - MeasureText(going.c_str(), size)) / 2, y - size * 2, size, RAYWHITE);
            DrawRectangle(x, y, wide, size / 2, Color{70, 24, 28, 255});
            DrawRectangle(x, y, static_cast<int>(static_cast<float>(wide) * seen.progress), size / 2, Color{214, 40, 44, 255});
        }
        else
        {
            const std::string line = seen.over ? Words::tr("Fin de la repetición. Cierra la ventana.") : Words::tr("Repetición") + (which.empty() ? "" : "   " + which) + (seen.fight + 1 < seen.fights ? "   " + Words::tr("F8: siguiente") : "");
            text(line.c_str(), margin, GetScreenHeight() - size - margin, seen.over ? Color{255, 176, 72, 255} : RAYWHITE);
        }
    }
    std::string notice = net.lost ? Words::tr("Se perdió la conexión con la sala. Cierra y vuelvan a entrar.")
                         : net.diverged ? Words::tr("Las partidas ya no coinciden. Cierren y vuelvan a entrar.")
                                        : "";
    if (notice.empty() && net.waitingFor >= 0)
    {
        const auto &people = NetSession::people();
        notice = Words::tr("Esperando a ") + (net.waitingFor < static_cast<int>(people.size()) && !people[static_cast<size_t>(net.waitingFor)].name.empty() ? people[static_cast<size_t>(net.waitingFor)].name : Words::tr("los demás")) + "...";
    }
    if (!notice.empty())
        text(notice.c_str(), (GetScreenWidth() - MeasureText(notice.c_str(), size)) / 2, GetScreenHeight() / 2 - size / 2, Color{255, 176, 72, 255});
    if (std::chrono::steady_clock::now() < m_until)
        text(m_message.c_str(), margin, GetScreenHeight() - size - margin, RAYWHITE);
}

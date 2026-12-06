// Material.h - Material Design 3 primitives for the rVclient Text Chat app.
//
// Implements the parts of M3 that matter for this UI:
//   * Tonal palette + surface tint (M3: elevation = surface tinted toward primary)
//   * 6 elevation levels (tint opacity + layered shadow)
//   * State layers (hover 8%, focus/pressed 10%) composited over a component
//   * Ripple animation expanding from the press point
//   * M3 type scale and the 4dp spacing / shape scales
#pragma once
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <memory>
#include <algorithm>
#include <cmath>

namespace md {

using namespace Gdiplus;

inline Color Argb(BYTE a, BYTE r, BYTE g, BYTE b) { return Color(a, r, g, b); }
inline Color Rgb(DWORD hex) { return Color(255, (BYTE)(hex >> 16), (BYTE)(hex >> 8), (BYTE)hex); }
inline Color WithAlpha(const Color& c, BYTE a) { return Color(a, c.GetR(), c.GetG(), c.GetB()); }

// Alpha-composite fg over bg, returning an opaque color.
inline Color Over(const Color& fg, const Color& bg)
{
    const float a = fg.GetA() / 255.0f;
    auto mix = [&](BYTE f, BYTE b) { return (BYTE)(f * a + b * (1.0f - a) + 0.5f); };
    return Color(255, mix(fg.GetR(), bg.GetR()), mix(fg.GetG(), bg.GetG()), mix(fg.GetB(), bg.GetB()));
}

// M3 dark color scheme, source color = rVclient violet (#8B5CF6).
struct Scheme
{
    Color primary              = Rgb(0xCFBCFF);
    Color onPrimary            = Rgb(0x381E72);
    Color primaryContainer     = Rgb(0x4F378B);
    Color onPrimaryContainer   = Rgb(0xEADDFF);
    Color secondary            = Rgb(0xCCC2DC);
    Color secondaryContainer   = Rgb(0x4A4458);
    Color onSecondaryContainer = Rgb(0xE8DEF8);
    Color tertiary             = Rgb(0xEFB8C8);
    Color error                = Rgb(0xF2B8B5);
    Color errorContainer       = Rgb(0x8C1D18);
    Color surface              = Rgb(0x141218);
    Color onSurface            = Rgb(0xE6E0E9);
    Color onSurfaceVariant     = Rgb(0xCAC4D0);
    Color surfaceVariant       = Rgb(0x49454F);
    Color outline              = Rgb(0x938F99);
    Color outlineVariant       = Rgb(0x49454F);
    Color surfaceTint          = Rgb(0xCFBCFF);
    Color success              = Rgb(0x7FD98F);
};

inline const Scheme& S() { static Scheme s; return s; }

// M3 elevation: the surface tinted toward primary. Level 0..5.
inline Color SurfaceAt(int level)
{
    static const float opacity[6] = { 0.00f, 0.05f, 0.08f, 0.11f, 0.12f, 0.14f };
    const int L = (std::max)(0, (std::min)(5, level));
    return Over(WithAlpha(S().surfaceTint, (BYTE)(opacity[L] * 255.0f + 0.5f)), S().surface);
}

namespace shape {
    constexpr float none = 0.f, xs = 4.f, sm = 8.f, md = 12.f, lg = 16.f, xl = 28.f, full = 9999.f;
}

struct TypeStyle { float size; bool bold; };
namespace type {
    constexpr TypeStyle headlineS{ 24.f, false };
    constexpr TypeStyle titleL   { 22.f, false };
    constexpr TypeStyle titleM   { 16.f, true  };
    constexpr TypeStyle titleS   { 14.f, true  };
    constexpr TypeStyle bodyL    { 16.f, false };
    constexpr TypeStyle bodyM    { 14.f, false };
    constexpr TypeStyle bodyS    { 12.f, false };
    constexpr TypeStyle labelL   { 14.f, true  };
    constexpr TypeStyle labelM   { 12.f, true  };
    constexpr TypeStyle labelS   { 11.f, true  };
}

inline std::unique_ptr<GraphicsPath> RoundRect(const RectF& r, float radius)
{
    auto p = std::make_unique<GraphicsPath>();
    float d = radius * 2.0f;
    if (radius >= shape::full) d = (std::min)(r.Width, r.Height);
    d = (std::min)(d, (std::min)(r.Width, r.Height));
    if (d <= 0.5f) { p->AddRectangle(r); return p; }
    p->AddArc(r.X, r.Y, d, d, 180, 90);
    p->AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
    p->AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90);
    p->AddArc(r.X, r.GetBottom() - d, d, d, 90, 90);
    p->CloseFigure();
    return p;
}

inline void FillRound(Graphics& g, const RectF& r, float radius, const Color& c)
{
    auto p = RoundRect(r, radius);
    SolidBrush b(c);
    g.FillPath(&b, p.get());
}

inline void StrokeRound(Graphics& g, const RectF& r, float radius, const Color& c, float w = 1.f)
{
    RectF in(r.X + w * 0.5f, r.Y + w * 0.5f, r.Width - w, r.Height - w);
    auto p = RoundRect(in, radius);
    Pen pen(c, w);
    g.DrawPath(&pen, p.get());
}

// M3 shadow, approximated by layering translucent rounded rects.
inline void Shadow(Graphics& g, const RectF& r, float radius, int level)
{
    if (level <= 0) return;
    static const float yOff[6] = { 0, 1, 2, 3, 4, 6 };
    static const float blur[6] = { 0, 3, 5, 7, 9, 12 };
    const int L = (std::max)(0, (std::min)(5, level));
    const int steps = (int)blur[L];
    for (int i = steps; i >= 1; --i)
    {
        const float e = (float)i;
        RectF s(r.X - e, r.Y - e + yOff[L], r.Width + e * 2, r.Height + e * 2);
        SolidBrush b(Argb((BYTE)(10 + 26 / i), 0, 0, 0));
        auto p = RoundRect(s, radius + e);
        g.FillPath(&b, p.get());
    }
}

enum class StateLayer { None, Hover, Focus, Pressed, Dragged };
inline BYTE StateAlpha(StateLayer s)
{
    switch (s) {
        case StateLayer::Hover:   return (BYTE)(0.08f * 255);
        case StateLayer::Focus:   return (BYTE)(0.10f * 255);
        case StateLayer::Pressed: return (BYTE)(0.10f * 255);
        case StateLayer::Dragged: return (BYTE)(0.16f * 255);
        default: return 0;
    }
}
inline void ApplyStateLayer(Graphics& g, const RectF& r, float radius,
                            const Color& onColor, StateLayer s)
{
    BYTE a = StateAlpha(s);
    if (!a) return;
    FillRound(g, r, radius, WithAlpha(onColor, a));
}

// Ripple: expands from the press point and fades as it grows.
struct Ripple
{
    bool   active = false;
    PointF origin = PointF(0, 0);
    float  t = 0.f;
    RectF  bounds = RectF(0, 0, 0, 0);
    float  radius = shape::sm;

    void Start(PointF p, const RectF& b, float rad)
    { active = true; origin = p; t = 0.f; bounds = b; radius = rad; }

    void Tick(float dt)
    { if (!active) return; t += dt / 0.45f; if (t >= 1.f) { t = 1.f; active = false; } }

    void Draw(Graphics& g, const Color& onColor) const
    {
        if (!active) return;
        const float maxR = std::sqrt(bounds.Width * bounds.Width + bounds.Height * bounds.Height);
        const float r = maxR * (0.15f + 0.85f * t);
        const BYTE a = (BYTE)((1.0f - t) * 0.12f * 255);
        if (!a) return;
        auto clip = RoundRect(bounds, radius);
        GraphicsContainer gc = g.BeginContainer();
        g.SetClip(clip.get());
        SolidBrush b(WithAlpha(onColor, a));
        g.FillEllipse(&b, origin.X - r, origin.Y - r, r * 2, r * 2);
        g.EndContainer(gc);
    }
};

enum class Align { Left, Center, Right };

inline void Text(Graphics& g, const wchar_t* s, const RectF& box, const TypeStyle& ts,
                 const Color& c, Align a = Align::Left, bool vcenter = true)
{
    Font f(L"Segoe UI", ts.size, ts.bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    SolidBrush b(c);
    StringFormat sf;
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    sf.SetTrimming(StringTrimmingEllipsisCharacter);
    if (a == Align::Center) sf.SetAlignment(StringAlignmentCenter);
    if (a == Align::Right)  sf.SetAlignment(StringAlignmentFar);
    if (vcenter) sf.SetLineAlignment(StringAlignmentCenter);
    g.DrawString(s, -1, &f, box, &sf, &b);
}

inline float TextWidth(Graphics& g, const wchar_t* s, const TypeStyle& ts)
{
    Font f(L"Segoe UI", ts.size, ts.bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    RectF box;
    g.MeasureString(s, -1, &f, PointF(0, 0), &box);
    return box.Width;
}

} // namespace md

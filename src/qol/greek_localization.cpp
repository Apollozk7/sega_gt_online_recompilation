#define NOMINMAX
#include "qol/greek_localization.h"
#include "render/xbox_graphics.h"
#include "cpu.h"
#include "xbox/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <ostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>
#endif

namespace sgt::greek
{
namespace
{
#include "qol/greek_messages.inc"

struct GreekSpriteEntry
{
    unsigned id;
    const char16_t* text;
};

constexpr GreekSpriteEntry k_greek_sprites[] =
{
    // Main menu & mode buttons
    {15174, u"ΧΡΟΝΙΚΟ"},
    {15176, u"ΣΥΓΚΕΝΤΡΩΣΗ"},
    {15178, u"ΕΠΑΝΑΛΗΨΗ"},
    {15180, u"ΔΙΑΔΙΚΤΥΟ"},
    {15183, u"ΕΠΙΛΟΓΕΣ"},
    {15186, u"ΓΡΗΓΟΡΟΣ ΑΓΩΝΑΣ"},
    {15189, u"ΑΠΟΘΗΚΕΥΣΗ / ΦΟΡΤΩΣΗ"},
    {15194, u"ΣΤΟΥΝΤΙΟ ΑΓΩΝΩΝ"},
    {15197, u"ΧΡΟΝΟΜΕΤΡΗΣΗ"},

    // Title & loading banners
    {15019, u"ΠΑΤΗΣΤΕ START"},
    {14636, u"ΦΟΡΤΩΣΗ..."},
    {14637, u"ΦΟΡΤΩΣΗ..."},
    {14638, u"ΑΚΥΡΩΣΗ"},
    {14640, u"ΕΞΟΔΟΣ"},
    {14671, u"ΠΑΜΕ!"},
    {14672, u"ΠΑΜΕ!"},
    {14673, u"ΛΑΘΟΣ ΚΑΤΕΥΘΥΝΣΗ"},

    // Opening / Save & Load
    {17331, u"ΦΟΡΤΩΣΗ ΠΑΙΧΝΙΔΙΟΥ"},
    {17334, u"ΝΕΟ ΠΑΙΧΝΙΔΙ"},
    {16860, u"ΔΙΑΓΡΑΦΗ"},
    {16861, u"ΕΠΕΞΕΡΓΑΣΙΑ"},
    {16865, u"ΚΑΛΥΤΕΡΟΣ"},
    {16866, u"ΑΝΑΠΑΡΑΓΩΓΗ"},
    {16867, u"ΧΡΟΝΟΣ"},
    {16868, u"ΣΥΝΟΛΟ"},
    {16871, u"ΦΟΡΤΩΣΗ"},
    {16881, u"ΑΠΟΘΗΚΕΥΣΗ"},

    // Career hub (SEGA GT 2002)
    {15947, u"ΑΥΤΟΚΙΝΗΤΑ"},
    {15948, u"ΕΙΔΙΚΟΙ ΑΓΩΝΕΣ"},
    {15949, u"ΕΞΟΔΟΣ"},
    {15950, u"ΤΟ ΓΚΑΡΑΖ ΜΟΥ"},
    {15951, u"ΕΠΙΣΗΜΟΙ ΑΓΩΝΕΣ"},
    {15952, u"ΑΝΤΑΛΛΑΚΤΙΚΑ"},
    {15953, u"ΑΠΟΘΗΚΕΥΣΗ / ΦΟΡΤΩΣΗ"},
    {15954, u"ΜΕΤΑΧΕΙΡΙΣΜΕΝΑ"},

    // Common race / pause / replay / photo buttons
    {14552, u"ΕΞΟΔΟΣ"},
    {14553, u"ΦΑΝΤΑΣΜΑ"},
    {14554, u"ΕΠΑΝΑΛΗΨΗ"},
    {14555, u"ΕΠΑΝΑΛΗΨΗ ΑΓΩΝΑ"},
    {14556, u"ΑΠΟΘ. ΦΑΝΤΑΣΜΑΤΟΣ"},
    {14557, u"ΑΠΟΘ. ΕΠΑΝΑΛΗΨΗΣ"},
    {14573, u"ΕΞΟΔΟΣ"},
    {14607, u"ΚΑΜΕΡΑ"},
    {14608, u"ΣΥΛΛΟΓΗ"},
    {14609, u"ΚΥΡΙΟ ΜΕΝΟΥ"},
    {14610, u"ΟΚ"},
    {14611, u"ΦΩΤΟΓΡΑΦΙΑ"},
    {14612, u"ΛΕΙΤΟΥΡΓΙΑ ΦΩΤΟ"},
    {14613, u"ΕΛΕΓΧΟΣ ΧΡΟΝΟΥ ΟΧΙ"},
    {14614, u"ΕΛΕΓΧΟΣ ΧΡΟΝΟΥ ΝΑΙ"},

    // Car select / Quick Battle / Shop / Garage
    {15242, u"ΕΞΟΔΟΣ"},
    {15243, u"ΓΚΑΡΑΖ"},
    {15282, u"ΠΩΛΗΣΗ"},
    {15283, u"ΑΝΤΑΛΛΑΓΗ"},
    {15362, u"ΕΛΑΦΡΙΑ\nΒΕΛΤΙΩΣΗ"},
    {15364, u"ΚΑΝΟΝΙΚΟ"},
    {15373, u"ΓΥΡΟΙ"},
    {15374, u"ΟΜΑΔΑ"},
    {15376, u"ΠΑΙΚΤΗΣ 1"},
    {15377, u"ΠΑΙΚΤΗΣ 2"},
    {15386, u"ΑΓΩΝΑΣ CPU"},
    {15387, u"ΔΙΠΛΟΣ ΑΓΩΝΑΣ"},
    {15388, u"ΤΕΤΡΑΠΛΟΣ ΑΓΩΝΑΣ"},
    {15389, u"ΜΟΝΟΣ ΑΓΩΝΑΣ"},
    {15390, u"ΤΡΙΠΛΟΣ ΑΓΩΝΑΣ"},
    {15411, u"ΕΥΚΟΛΟ"},
    {15412, u"ΔΥΣΚΟΛΟ"},
    {15413, u"ΚΑΝΟΝΙΚΟ"},
    {15414, u"ΠΟΛΥ ΕΥΚΟΛΟ"},
    {15415, u"ΠΟΛΥ ΔΥΣΚΟΛΟ"},
    {15426, u"ΠΑΡΑΚΑΛΩ ΠΕΡΙΜΕΝΕΤΕ"},
    {15603, u"ΠΙΣΩ"},
    {15608, u"Κερδίστε αγώνες από τη δεκαετία του '70\nμέχρι σήμερα με αυτοκίνητα εποχής!"},
    {15609, u"ΕΝΑΡΞΗ"},
    {15612, u"ΣΥΓΧΑΡΗΤΗΡΙΑ!!"},
    {15613, u"ΑΓΩΝΑΣ"},
    {15669, u"ΑΝΤΑΛΛΑΚΤΙΚΑ"},
    {15711, u"ΑΓΩΝΑΣ"},
    {15715, u"Ολοκληρώστε την πίστα εντός ορίου χρόνου.\nΠοινή χρόνου για σύγκρουση ή έξοδο!"},
    {15721, u"Έναρξη 2ης σεζόν του SEGA GT 2002!"},
    {15741, u"ΕΝΑΡΞΗ"},
    {15806, u"ΑΛΛΑΓΗ"},
    {15812, u"ΒΕΛΤΙΩΣΗ"},
    {16008, u"ΔΕΝ ΠΩΛΕΙΤΑΙ"},
    {16037, u"Συγχαρητήρια!"},
    {16047, u"ΟΛΑ"},
    {16048, u"ΗΤΤΑ..."},
    {16049, u"ΝΙΚΗ!!"},
    {16050, u"ΕΠΙΤΥΧΙΑ!!"},
    {16052, u"ΖΗΜΙΑ!!"},
    {16065, u"ΕΠΙΤΥΧΙΑ!!"},
    {16066, u"ΑΠΟΤΥΧΙΑ"},

    // Options / Controller / Studio / Audio
    {16590, u"ΠΡΟΕΠΙΛΟΓΗ"},
    {16591, u"ΤΥΠΟΣ"},
    {16592, u"ΤΥΠΟΣ A"},
    {16593, u"ΤΥΠΟΣ B"},
    {16594, u"ΤΥΠΟΣ C"},
    {16595, u"ΤΥΠΟΣ D"},
    {16596, u"ΟΧΙ"},
    {16597, u"ΝΑΙ"},
    {16598, u"ΔΟΝΗΣΗ"},
    {16599, u"ΓΚΑΖΙ"},
    {16600, u"ΠΙΣΩ"},
    {16601, u"ΦΡΕΝΟ"},
    {16602, u"ΚΑΤΕΒΑΣΜΑ"},
    {16603, u"ΠΙΣΩ ΟΨΗ"},
    {16604, u"ΧΕΙΡΟΦΡΕΝΟ"},
    {16605, u"ΑΝΕΒΑΣΜΑ"},
    {16606, u"ΑΛΛΑΓΗ ΚΑΜΕΡΑΣ"},
    {16615, u"ΧΕΙΡΙΣΤΗΡΙΟ"},
    {16729, u"ΠΡΟΕΠΙΛΟΓΗ"},
    {17276, u"ΟΧΙ"},
    {17277, u"ΝΑΙ"},
    {17278, u"ΦΙΛΤΡΟ"},
    {17302, u"ΕΠΕΞΕΡΓΑΣΙΑ"},
    {17303, u"ΦΑΝΤΑΣΜΑ"},
    {17304, u"ΠΑΥΣΗ"},
    {17305, u"ΑΝΑΠΑΡΑΓΩΓΗ"},
    {17316, u"ΜΟΥΣΙΚΗ"},
    {17317, u"ΑΛΛΑΓΗ"},
    {17318, u"ΚΕΦΑΛΙ"},
    {17319, u"ΗΧΗΤΙΚΑ ΕΦΕ"},
    {17320, u"ΚΟΜΜΑΤΙ"},

    // Prize banners, sub-menus, license tests & online wait
    {17368, u"Κερδίσατε ένα ειδικό αυτοκίνητο!"},
    {17373, u"Κερδίσατε ένα αυτοκίνητο!"},
    {17378, u"Κερδίσατε ένα κρυφό αυτοκίνητο!"},
    {17383, u"Κερδίσατε ένα μπόνους αντικείμενο!"},
    {17388, u"Κερδίσατε ανταλλακτικά!"},
    {17393, u"Ξεκλειδώσατε νέα πίστα!"},
    {17394, u"Ξεκλειδώσατε νέα κατηγορία!"},
    {17557, u"ΑΚΥΡΩΣΗ"},
    {17558, u"ΟΧΙ"},
    {17559, u"ΟΚ"},
    {17560, u"ΑΛΛΑΓΗ ΜΟΥΣΙΚΗΣ"},
    {17561, u"ΑΚΥΡΩΣΗ"},
    {17562, u"ΑΛΛΑΓΗ ΑΥΤΟΚΙΝΗΤΟΥ"},
    {17563, u"ΑΛΛΑΓΗ ΧΡΩΜΑΤΟΣ"},
    {17564, u"ΕΞΟΔΟΣ"},
    {17565, u"ΕΠΙΛΟΓΗ ΑΝΤΑΛΛΑΚΤΙΚΩΝ"},
    {17566, u"ΑΛΛΑΓΗ ΑΓΩΝΑ"},
    {17567, u"ΠΑΡΑΛΕΙΨΗ"},
    {17568, u"ΑΛΛΑΓΗ ΠΙΣΤΑΣ"},
    {17569, u"ΝΑΙ"},
    {17622, u"ΕΞΟΔΟΣ ΑΠΟ ΠΙΣΤΑ"},
    {17623, u"ΠΡΟΣΚΡΟΥΣΗ ΣΕ ΤΟΙΧΟ"},
    {17624, u"ΛΗΞΗ ΧΡΟΝΟΥ"},
    {17625, u"Αποκτήσατε δίπλωμα!"},
    {17629, u"ΕΠΙΤΥΧΙΑ!!"},
    {17630, u"ΑΠΟΤΥΧΙΑ"},
    {17777, u"ΠΑΡΑΚΑΛΩ ΠΕΡΙΜΕΝΕΤΕ\nΟ ΔΙΟΡΓΑΝΩΤΗΣ ΕΠΙΛΕΓΕΙ..."},
    {17875, u"ΜΕΝΟΥ ΑΓΩΝΑ"},
    {17907, u"ΠΑΡΑΚΑΛΩ ΠΕΡΙΜΕΝΕΤΕ"},
    {17930, u"ΜΕΝΟΥ ΑΓΩΝΑ"},
    {18013, u"ΜΕΝΟΥ ΑΓΩΝΑ"},
};

// Verified original English (and shared menu) UI text sprites re-rasterized at 4x HD when HD fonts are enabled.
constexpr GreekSpriteEntry k_english_hd_sprites[] =
{
    // Main menu & mode buttons
    {15174, u"CHRONICLE MODE"},
    {15176, u"GATHERING MODE"},
    {15178, u"GARAGE TUNES GALLERY"},
    {15180, u"ONLINE MODE"},
    {15183, u"OPTIONS"},
    {15186, u"QUICK BATTLE"},
    {15189, u"SAVE/LOAD"},
    {15192, u"SEGA GT 2002"},
    {15194, u"REPLAY STUDIO"},
    {15197, u"TIME ATTACK"},

    // Title & loading banners
    {15019, u"• PRESS START BUTTON"},
    {15020, u"• APPUYER SUR START"},
    {15021, u"• START DRÜCKEN"},
    {15022, u"• Premere START per iniziare"},
    {15023, u"• Presionar START para comenzar"},
    {14636, u"NOW LOADING"},
    {14638, u"CANCEL"},
    {14640, u"EXIT"},
    {14673, u"WRONG WAY"},

    // Opening / Save & Load
    {17331, u"LOAD GAME"},
    {17334, u"NEW GAME"},
    {16860, u"DELETE"},
    {16865, u"BEST LAP"},
    {16866, u"PLAY TIME"},
    {16867, u"TIME"},
    {16868, u"TOTAL TIME"},
    {16871, u"LOAD"},
    {16881, u"SAVE"},

    // Career hub (SEGA GT 2002)
    {15947, u"CAR SHOP"},
    {15948, u"EVENT RACE"},
    {15949, u"EXIT"},
    {15950, u"MY GARAGE"},
    {15951, u"OFFICIAL RACE"},
    {15952, u"PARTS SHOP"},
    {15953, u"SAVE/LOAD"},
    {15954, u"USED PARTS SHOP"},

    // Common race / pause / replay / photo buttons
    {14552, u"EXIT"},
    {14553, u"GHOST CAR"},
    {14554, u"REPLAY"},
    {14555, u"RETRY"},
    {14556, u"SAVE GHOST"},
    {14557, u"SAVE REPLAY"},
    {14573, u"EXIT"},
    {14607, u"CHANGE CAMERA"},
    {14608, u"GALLERY"},
    {14609, u"MAIN VIEW"},
    {14610, u"OK"},
    {14611, u"CHANGE PHOTO"},
    {14612, u"PHOTO MODE"},
    {14613, u"TIME COUNT OFF"},
    {14614, u"TIME COUNT ON"},

    // Car select / Quick Battle / Shop / Garage / Chronicle / Official
    {15242, u"EXIT"},
    {15243, u"GARAGE"},
    {15282, u"SELL"},
    {15283, u"TRADE IN"},
    {15361, u"AT"},
    {15362, u"LIGHT\nTUNED"},
    {15363, u"MT"},
    {15364, u"NORMAL"},
    {15373, u"LAP"},
    {15374, u"TEAM"},
    {15376, u"PLAYER 1"},
    {15377, u"PLAYER 2"},
    {15386, u"CPU RACE"},
    {15387, u"DUAL RACE"},
    {15388, u"FOURTH RACE"},
    {15389, u"SINGLE RACE"},
    {15390, u"TRIPLE RACE"},
    {15411, u"EASY"},
    {15412, u"HARD"},
    {15413, u"NORMAL"},
    {15414, u"VERY EASY"},
    {15415, u"VERY HARD"},
    {15426, u"PLEASE WAIT"},
    {15609, u"START"},
    {15665, u"AT"},
    {15666, u"MT"},
    {15684, u"AT"},
    {15688, u"MT"},
    {15721, u"The second season is here!!\nBecome the fastest driver in the world!\nWIN IT ALL!!"},
    {15741, u"START"},
    {15751, u"AT"},
    {15755, u"MT"},
    {15806, u"CHANGE"},
    {15812, u"TUNE"},
    {16008, u"NOT FOR SALE"},
    {16037, u"congratulations!"},
    {16052, u"BROKEN!!"},

    // Options / Controller / Studio / Audio
    {16590, u"DEFAULT"},
    {16591, u"TYPE"},
    {16592, u"A"},
    {16593, u"B"},
    {16594, u"C"},
    {16595, u"D"},
    {16596, u"OFF"},
    {16597, u"ON"},
    {16598, u"VIBRATION"},
    {16599, u"ACCELERATOR"},
    {16600, u"BACK"},
    {16601, u"BRAKE"},
    {16602, u"DOWN SHIFT"},
    {16603, u"LOOK BACK"},
    {16604, u"SIDE BRAKE"},
    {16605, u"UP SHIFT"},
    {16606, u"VIEW CHANGE"},
    {16615, u"CHANGE CONTROLLER TYPE"},
    {16729, u"DEFAULT"},
    {17276, u"FILTER OFF"},
    {17277, u"FILTER ON"},
    {17278, u"SELECT A FILTER"},
    {17302, u"EDIT"},
    {17303, u"GHOST PLAY"},
    {17304, u"PAUSE"},
    {17305, u"PLAY"},
    {17316, u"BGM VOLUME"},
    {17317, u"CHANGE SOUNDTRACK"},
    {17318, u"HEADPHONE"},
    {17319, u"SE VOLUME"},
    {17320, u"TRACK"},

    // Prize banners, sub-menus, license penalties, online & gathering
    {17368, u"Goods acquisition!"},
    {17394, u"You received a special prize!"},
    {17557, u"CANCEL"},
    {17558, u"NO"},
    {17559, u"OK"},
    {17560, u"YES"},
    {17561, u"CHANGE BGM"},
    {17562, u"CANCEL"},
    {17563, u"CHANGE CAR"},
    {17564, u"CHANGE COLOR"},
    {17565, u"EXIT"},
    {17566, u"SELECT PARTS"},
    {17567, u"CHANGE RACE"},
    {17568, u"SKIP"},
    {17569, u"CHANGE STAGE"},
    {17622, u"Drive over the curve."},
    {17623, u"Half spin"},
    {17624, u"Off the track"},
    {17625, u"Hit pylon"},
    {17777, u"PLEASE WAIT\nMASTER IS SELECTING..."},
    {17875, u"In-game menu"},
    {17907, u"PLEASE WAIT"},
    {17930, u"In-game menu"},
    {18013, u"In-game menu"},
    {18052, u"CLEAR !!"},
    {18064, u"FAILED..."},
    {18065, u"GYMKHANA"},
    {18079, u"LIMITED TIME"},
    {18084, u"REQUIRE"},
    {18090, u"TECHNICAL TEST"},
    {18091, u"TIME SURVIVAL"},
    {18092, u"AT"},
    {18096, u"MT"},
};

std::atomic_bool g_greek_enabled{false};

struct CachedGreekFont
{
    uint32_t height = 0;
    uint32_t atlas_w = 0;
    uint32_t atlas_h = 0;
    uint32_t texture_header_addr = 0;
    uint32_t glyphs_addr = 0;
    uint32_t glyph_count = 0;
};

std::map<uint32_t, CachedGreekFont> g_font_cache;
uint32_t g_messages_block = 0;

#ifdef _WIN32
struct DWriteState
{
    Microsoft::WRL::ComPtr<IDWriteFactory> factory;
    Microsoft::WRL::ComPtr<IDWriteGdiInterop> interop;
    Microsoft::WRL::ComPtr<IDWriteRenderingParams> params;
    bool initialized = false;
    bool ok = false;

    bool ensure()
    {
        if (initialized)
            return ok;
        initialized = true;
        ok = SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) &&
             SUCCEEDED(factory->GetGdiInterop(&interop)) &&
             SUCCEEDED(factory->CreateCustomRenderingParams(1.f, 0.f, 0.f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                            DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, &params));
        return ok;
    }
};

DWriteState& dwrite()
{
    static DWriteState state;
    return state;
}

class GrayscaleTextRenderer final : public IDWriteTextRenderer
{
    IDWriteBitmapRenderTarget* target;
    IDWriteRenderingParams* params;

public:
    GrayscaleTextRenderer(IDWriteBitmapRenderTarget* t, IDWriteRenderingParams* p) : target(t), params(p)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IDWritePixelSnapping) || id == __uuidof(IDWriteTextRenderer))
        {
            *out = this;
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* out) override { *out = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* out) override { *out = {1, 0, 0, 1, 0, 0}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* out) override { *out = 1; return S_OK; }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode,
                                           const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override
    {
        return target->DrawGlyphRun(x, y, mode, run, params, RGB(255, 255, 255), nullptr);
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override { return E_NOTIMPL; }
};

bool rasterize_alpha_mask(const wchar_t* text, UINT32 length, float font_size, DWRITE_FONT_WEIGHT weight,
                          float max_w, DWRITE_TEXT_ALIGNMENT align, int& out_w, int& out_h,
                          float& out_advance, std::vector<uint8_t>& out_alpha)
{
    auto& dw = dwrite();
    if (!dw.ensure())
        return false;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw.factory->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, font_size,
                                            enabled() ? L"el-GR" : L"en-US", &format)))
        return false;
    format->SetTextAlignment(align);
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (FAILED(dw.factory->CreateTextLayout(text, length, format.Get(), max_w, 4096.f, &layout)))
        return false;
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics)))
        return false;
    out_advance = metrics.widthIncludingTrailingWhitespace;
    const int pad = 4;
    const float visual_w = (std::max)(metrics.width, metrics.widthIncludingTrailingWhitespace);
    out_w = (std::max)(1, int(std::ceil(visual_w)) + pad * 2);
    out_h = (std::max)(1, int(std::ceil(metrics.height)) + pad * 2);
    Microsoft::WRL::ComPtr<IDWriteBitmapRenderTarget> target;
    if (FAILED(dw.interop->CreateBitmapRenderTarget(nullptr, out_w, out_h, &target)))
        return false;
    target->SetPixelsPerDip(1.f);
    const HDC dc = target->GetMemoryDC();
    PatBlt(dc, 0, 0, out_w, out_h, BLACKNESS);
    GrayscaleTextRenderer painter(target.Get(), dw.params.Get());
    const float draw_x = align == DWRITE_TEXT_ALIGNMENT_CENTER ? (out_w - max_w) * 0.5f : float(pad);
    if (FAILED(layout->Draw(nullptr, &painter, draw_x, float(pad))))
        return false;
    DIBSECTION dib{};
    GetObjectW(GetCurrentObject(dc, OBJ_BITMAP), sizeof(dib), &dib);
    if (!dib.dsBm.bmBits || dib.dsBm.bmBitsPixel != 32)
        return false;
    const auto* bits = static_cast<const uint8_t*>(dib.dsBm.bmBits);
    out_alpha.resize(size_t(out_w) * out_h);
    for (int y = 0; y < out_h; ++y)
    {
        const auto* row = bits + y * dib.dsBm.bmWidthBytes;
        for (int x = 0; x < out_w; ++x)
        {
            const uint8_t* p = row + x * 4;
            out_alpha[size_t(y) * out_w + x] = (std::max)({p[0], p[1], p[2]});
        }
    }
    return true;
}
#endif

// Encodes a pure-white RGB + 8-bit alpha image into Xbox BC3/DXT5 blocks.
void encode_white_alpha_dxt5(const uint8_t* alpha, uint32_t w, uint32_t h, uint8_t* dst)
{
    for (uint32_t by = 0; by < h; by += 4)
    {
        for (uint32_t bx = 0; bx < w; bx += 4)
        {
            uint8_t a_vals[16];
            uint8_t a_min = 255, a_max = 0;
            for (uint32_t y = 0; y < 4; ++y)
            {
                for (uint32_t x = 0; x < 4; ++x)
                {
                    const uint8_t a = alpha[size_t(by + y) * w + (bx + x)];
                    a_vals[y * 4 + x] = a;
                    if (a < a_min) a_min = a;
                    if (a > a_max) a_max = a;
                }
            }
            dst[0] = a_max;
            dst[1] = a_min;
            uint64_t bits = 0;
            if (a_max > a_min)
            {
                uint8_t palette[8];
                palette[0] = a_max;
                palette[1] = a_min;
                for (int i = 1; i <= 6; ++i)
                    palette[i + 1] = uint8_t(((7 - i) * a_max + i * a_min + 3) / 7);
                for (int i = 0; i < 16; ++i)
                {
                    uint32_t best_idx = 0;
                    int best_err = 999;
                    for (uint32_t p = 0; p < 8; ++p)
                    {
                        const int err = std::abs(int(a_vals[i]) - int(palette[p]));
                        if (err < best_err)
                        {
                            best_err = err;
                            best_idx = p;
                        }
                    }
                    bits |= uint64_t(best_idx) << (i * 3);
                }
            }
            for (int i = 0; i < 6; ++i)
                dst[2 + i] = uint8_t((bits >> (i * 8)) & 0xffu);
            // Color block: pure white (0xffff, 0xffff) with index 0 for all 16 pixels.
            dst[8] = 0xff;
            dst[9] = 0xff;
            dst[10] = 0xff;
            dst[11] = 0xff;
            dst[12] = 0;
            dst[13] = 0;
            dst[14] = 0;
            dst[15] = 0;
            dst += 16;
        }
    }
}

struct XprGlyph
{
    float u0, v0, u1, v1;
    int16_t offset;
    int16_t width;
    int16_t advance;
    uint16_t unicode;
};
static_assert(sizeof(XprGlyph) == 24);

std::vector<uint16_t> build_greek_codepoints()
{
    std::vector<uint16_t> cps;
    for (uint16_t c = 0x0020; c <= 0x007e; ++c) cps.push_back(c);
    const uint16_t latin_extra[] = {0x00a0, 0x00a9, 0x00ab, 0x00b0, 0x00bb, 0x00d7, 0x00fc};
    for (uint16_t c : latin_extra) cps.push_back(c);
    for (uint16_t c = 0x0384; c <= 0x03ce; ++c)
    {
        if (c == 0x038b || c == 0x038d || c == 0x03a2) continue;
        cps.push_back(c);
    }
    const uint16_t symbols[] =
    {
        0x2013, 0x2014, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2026,
        0x2160, 0x2161, 0x2162, 0x2163, 0x2164, 0x2165, 0x2166, 0x2167, 0x2168, 0x2169,
        0x2192, 0x21d4, 0x25a1, 0x25cb, 0x309c, 0xff1a, 0xff5e
    };
    for (uint16_t c : symbols) cps.push_back(c);
    std::sort(cps.begin(), cps.end());
    cps.erase(std::unique(cps.begin(), cps.end()), cps.end());
    return cps;
}

const CachedGreekFont* build_or_get_greek_font(Cpu& cpu, XboxGraphics* graphics, uint32_t height, std::ostream& log)
{
    height = std::clamp(height, 10u, 48u);
    if (const auto it = g_font_cache.find(height); it != g_font_cache.end())
        return &it->second;
#ifndef _WIN32
    (void)cpu; (void)graphics; (void)log;
    return nullptr;
#else
    if (!graphics || !graphics->memory())
        return nullptr;
    auto& dw = dwrite();
    if (!dw.ensure())
        return nullptr;

    constexpr uint32_t hd_scale = 4;
    constexpr uint32_t atlas_w = 512;
    const uint32_t cell_h = height + 2;
    const auto codepoints = build_greek_codepoints();

    // Render each glyph at 4x resolution via DirectWrite.
    struct RenderedGlyph
    {
        uint16_t cp = 0;
        int16_t offset = 0;
        int16_t width = 1;
        int16_t advance = 1;
        int hd_w = 0, hd_h = 0;
        std::vector<uint8_t> hd_alpha;
    };

    Microsoft::WRL::ComPtr<IDWriteTextFormat> format;
    const float font_em = float(height) * 0.78f * float(hd_scale);
    if (FAILED(dw.factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                            font_em, L"el-GR", &format)))
        return nullptr;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    std::vector<RenderedGlyph> rendered;
    rendered.reserve(codepoints.size());

    // Measure baseline alignment using a reference Greek+Latin string so every glyph shares one baseline.
    float line_top_offset = 0.f;
    {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> ref_layout;
        const wchar_t ref_str[] = L"ΑΒΓΆΈΉΊΌΎΏαβγδεζηθικλμνξοπρστυφχψωgjpqy";
        if (SUCCEEDED(dw.factory->CreateTextLayout(ref_str, UINT32(std::wcslen(ref_str)), format.Get(), 4096.f, 4096.f, &ref_layout)))
        {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(ref_layout->GetMetrics(&m)))
                line_top_offset = (float(cell_h * hd_scale) - m.height) * 0.5f;
        }
    }

    for (uint16_t cp : codepoints)
    {
        RenderedGlyph g;
        g.cp = cp;
        const wchar_t wch = wchar_t(cp);
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS m{};
        DWRITE_OVERHANG_METRICS ov{};
        if (FAILED(dw.factory->CreateTextLayout(&wch, 1, format.Get(), 4096.f, 4096.f, &layout)) ||
            FAILED(layout->GetMetrics(&m)) || FAILED(layout->GetOverhangMetrics(&ov)))
            continue;
        const float adv_px = m.widthIncludingTrailingWhitespace / float(hd_scale);
        const float left_ov = (std::max)(0.f, ov.left);
        const float right_ov = (std::max)(0.f, ov.right);
        const float ink_w_px = ((std::max)(m.width, m.widthIncludingTrailingWhitespace) + left_ov + right_ov) / float(hd_scale);
        const int16_t total_adv = int16_t((std::max)(1, int(std::round(adv_px))));
        if (cp == 0x0020 || cp == 0x00a0)
        {
            g.width = 1;
            g.offset = 0;
            g.advance = total_adv;
            g.hd_w = int(hd_scale);
            g.hd_h = int(cell_h * hd_scale);
            g.hd_alpha.assign(size_t(g.hd_w) * g.hd_h, 0);
            rendered.push_back(std::move(g));
            continue;
        }
        const int left_pad_px = 1 + int(std::ceil(left_ov / float(hd_scale)));
        const int cell_w = (std::max)(2, int(std::ceil(ink_w_px)) + 3);
        g.offset = int16_t(-left_pad_px + 1);
        g.width = int16_t(cell_w);
        g.advance = int16_t(total_adv - g.offset);
        g.hd_w = cell_w * int(hd_scale);
        g.hd_h = int(cell_h * hd_scale);
        Microsoft::WRL::ComPtr<IDWriteBitmapRenderTarget> target;
        if (FAILED(dw.interop->CreateBitmapRenderTarget(nullptr, g.hd_w, g.hd_h, &target)))
            continue;
        target->SetPixelsPerDip(1.f);
        const HDC dc = target->GetMemoryDC();
        PatBlt(dc, 0, 0, g.hd_w, g.hd_h, BLACKNESS);
        GrayscaleTextRenderer painter(target.Get(), dw.params.Get());
        if (FAILED(layout->Draw(nullptr, &painter, float(left_pad_px * int(hd_scale)), line_top_offset)))
            continue;
        DIBSECTION dib{};
        GetObjectW(GetCurrentObject(dc, OBJ_BITMAP), sizeof(dib), &dib);
        if (!dib.dsBm.bmBits || dib.dsBm.bmBitsPixel != 32)
            continue;
        const auto* bits = static_cast<const uint8_t*>(dib.dsBm.bmBits);
        g.hd_alpha.resize(size_t(g.hd_w) * g.hd_h);
        for (int y = 0; y < g.hd_h; ++y)
        {
            const auto* row = bits + y * dib.dsBm.bmWidthBytes;
            for (int x = 0; x < g.hd_w; ++x)
            {
                const uint8_t* p = row + x * 4;
                g.hd_alpha[size_t(y) * g.hd_w + x] = (std::max)({p[0], p[1], p[2]});
            }
        }
        rendered.push_back(std::move(g));
    }

    // Shelf-pack glyphs to determine minimal power-of-two atlas height (256 or 512).
    struct PackedPos { uint32_t x, y; };
    std::vector<PackedPos> positions(rendered.size());
    uint32_t cur_x = 1, cur_y = 1;
    for (size_t i = 0; i < rendered.size(); ++i)
    {
        const uint32_t gw = uint32_t(rendered[i].width);
        if (cur_x + gw + 2 > atlas_w)
        {
            cur_x = 1;
            cur_y += cell_h + 1;
        }
        positions[i] = {cur_x, cur_y};
        cur_x += gw + 2;
    }
    const uint32_t needed_h = cur_y + cell_h + 1;
    uint32_t atlas_h = 256;
    while (atlas_h < needed_h && atlas_h < 1024)
        atlas_h <<= 1;

    const uint32_t hd_w = atlas_w * hd_scale;
    const uint32_t hd_h = atlas_h * hd_scale;
    std::vector<uint8_t> hd_bgra(size_t(hd_w) * hd_h * 4, 0);
    std::vector<uint8_t> lo_alpha(size_t(atlas_w) * atlas_h, 0);
    std::vector<XprGlyph> glyphs;
    glyphs.reserve(rendered.size());

    for (size_t i = 0; i < rendered.size(); ++i)
    {
        const auto& g = rendered[i];
        const uint32_t px = positions[i].x;
        const uint32_t py = positions[i].y;
        if (py + cell_h > atlas_h)
            continue;
        for (int y = 0; y < g.hd_h; ++y)
        {
            const uint32_t dy = py * hd_scale + uint32_t(y);
            uint8_t* dst = hd_bgra.data() + (size_t(dy) * hd_w + px * hd_scale) * 4;
            const uint8_t* src = g.hd_alpha.data() + size_t(y) * g.hd_w;
            for (int x = 0; x < g.hd_w; ++x)
            {
                dst[x * 4 + 0] = 255;
                dst[x * 4 + 1] = 255;
                dst[x * 4 + 2] = 255;
                dst[x * 4 + 3] = src[x];
            }
        }
        // Box-downsample 4x -> 1x for the guest DXT5 fallback texture.
        for (uint32_t y = 0; y < cell_h; ++y)
        {
            for (uint32_t x = 0; x < uint32_t(g.width); ++x)
            {
                unsigned sum = 0;
                for (uint32_t sy = 0; sy < hd_scale; ++sy)
                    for (uint32_t sx = 0; sx < hd_scale; ++sx)
                        sum += g.hd_alpha[size_t(y * hd_scale + sy) * g.hd_w + (x * hd_scale + sx)];
                lo_alpha[size_t(py + y) * atlas_w + (px + x)] = uint8_t((sum + 8u) / 16u);
            }
        }
        XprGlyph xg{};
        xg.u0 = float(px) / float(atlas_w - 1);
        xg.v0 = float(py) / float(atlas_h - 1);
        xg.u1 = float(px + uint32_t(g.width)) / float(atlas_w - 1);
        xg.v1 = float(py + cell_h) / float(atlas_h - 1);
        xg.offset = g.offset;
        xg.width = g.width;
        xg.advance = g.advance;
        xg.unicode = g.cp;
        glyphs.push_back(xg);
    }

    // Allocate persistent guest physical memory for DXT5 pixels + D3DTexture header + XprGlyph array.
    const uint32_t dxt5_bytes = (atlas_w / 4) * (atlas_h / 4) * 16;
    const uint32_t header_offset = dxt5_bytes;
    const uint32_t glyphs_offset = header_offset + 32;
    const uint32_t total_bytes = glyphs_offset + uint32_t(glyphs.size() * sizeof(XprGlyph));
    const uint32_t guest_base = graphics->memory()->allocate_contiguous(cpu, total_bytes, 0, 0xffffffffu, 4096);
    if (!guest_base)
        return nullptr;

    encode_white_alpha_dxt5(lo_alpha.data(), atlas_w, atlas_h, cpu.host(guest_base));

    const uint32_t dma_offset = graphics->memory()->physical_address(cpu, guest_base);
    uint32_t log2_w = 0, log2_h = 0;
    for (uint32_t t = atlas_w; t > 1; t >>= 1) ++log2_w;
    for (uint32_t t = atlas_h; t > 1; t >>= 1) ++log2_h;
    const uint32_t d3d_format = (log2_h << 24) | (log2_w << 20) | (1u << 16) | (0x0fu << 8) | 0x29u;

    const uint32_t header_addr = guest_base + header_offset;
    cpu.wr32(header_addr + 0x00, 0x00040001u);
    cpu.wr32(header_addr + 0x04, dma_offset);
    cpu.wr32(header_addr + 0x08, 0);
    cpu.wr32(header_addr + 0x0c, d3d_format);
    cpu.wr32(header_addr + 0x10, 0);

    const uint32_t glyphs_addr = guest_base + glyphs_offset;
    std::memcpy(cpu.host(glyphs_addr), glyphs.data(), glyphs.size() * sizeof(XprGlyph));

    graphics->register_greek_font_atlas(dma_offset, hd_w, hd_h, std::move(hd_bgra));

    CachedGreekFont entry{};
    entry.height = height;
    entry.atlas_w = atlas_w;
    entry.atlas_h = atlas_h;
    entry.texture_header_addr = header_addr;
    entry.glyphs_addr = glyphs_addr;
    entry.glyph_count = uint32_t(glyphs.size());

    log << "Built Greek DirectWrite font atlas (height=" << height << ", " << atlas_w << "x" << atlas_h
        << ", 4x HD=" << hd_w << "x" << hd_h << ", " << glyphs.size() << " glyphs, dma=0x"
        << std::hex << dma_offset << std::dec << ")\n" << std::flush;

    return &g_font_cache.emplace(height, entry).first->second;
#endif
}

uint32_t xpr_resource_header_size(uint32_t common)
{
    const uint32_t type = (common >> 16) & 7u;
    if (type == 4 || type == 5 || type == 6) return 0x14u;
    if (type == 3) return 0x0cu;
    return 0x14u;
}
} // namespace

void set_enabled(bool value)
{
    g_greek_enabled.store(value, std::memory_order_relaxed);
}

bool enabled()
{
    return g_greek_enabled.load(std::memory_order_relaxed);
}

void reset_session_cache()
{
    g_font_cache.clear();
    g_messages_block = 0;
}

void install_messages(Cpu& cpu, XboxVirtualMemory& memory, std::ostream& log)
{
    if (!enabled())
        return;
    const uint32_t table = cpu.rd32(0x0045b6a8u);
    if (!table)
        return;
    if (!g_messages_block)
    {
        uint32_t total_bytes = 0;
        for (const auto& entry : k_greek_messages)
        {
            const size_t len = std::char_traits<char16_t>::length(entry.text);
            total_bytes += uint32_t(((len + 1) * 2 + 3) & ~size_t(3));
        }
        g_messages_block = memory.allocate_pool(cpu, total_bytes);
        if (!g_messages_block)
            return;
        uint32_t cursor = g_messages_block;
        for (const auto& entry : k_greek_messages)
        {
            const size_t len = std::char_traits<char16_t>::length(entry.text);
            const size_t bytes = (len + 1) * 2;
            std::memcpy(cpu.host(cursor), entry.text, bytes);
            cursor += uint32_t((bytes + 3) & ~size_t(3));
        }
    }
    uint32_t cursor = g_messages_block;
    size_t patched = 0;
    for (const auto& entry : k_greek_messages)
    {
        const size_t len = std::char_traits<char16_t>::length(entry.text);
        const size_t bytes = (len + 1) * 2;
        cpu.wr32(table + uint32_t(entry.id) * 4u, cursor);
        cursor += uint32_t((bytes + 3) & ~size_t(3));
        ++patched;
    }
    log << "Installed " << patched << " Greek UTF-16 game messages at 0x"
        << std::hex << table << std::dec << ".\n" << std::flush;
}

uint32_t init_font_hook(Cpu& cpu, XboxGraphics* graphics, std::ostream& log)
{
    const uint32_t font_obj = cpu.r[1]; // __thiscall ECX
    const uint32_t buf = cpu.rd32(font_obj + 0x28u);
    const uint32_t res_size = xpr_resource_header_size(cpu.rd32(buf));
    const uint32_t meta = buf + res_size + 8u;
    const uint32_t version = cpu.rd32(meta);
    const uint32_t height = cpu.rd32(meta + 4u);

    if (enabled() && version == 0x00010000u)
    {
        if (const auto* greek = build_or_get_greek_font(cpu, graphics, height, log))
        {
            cpu.wr32(font_obj + 0x38u, greek->texture_header_addr);
            cpu.wr32(font_obj + 0x08u, greek->height);
            cpu.wr32(font_obj + 0x04u, greek->height);
            cpu.wr32(font_obj + 0x18u, greek->atlas_w);
            cpu.wr32(font_obj + 0x1cu, greek->atlas_h);
            cpu.wr32(font_obj + 0x14u, 8u);
            cpu.wr32(font_obj + 0x20u, greek->glyph_count);
            cpu.wr32(font_obj + 0x24u, greek->glyphs_addr);
            cpu.r[0] = 0;
            return cpu.pop32();
        }
    }

    // Exact original 0x00178f60 behaviour for non-Greek languages.
    cpu.wr32(font_obj + 0x38u, buf);
    cpu.wr32(font_obj + 0x08u, height);
    cpu.wr32(font_obj + 0x04u, height);
    cpu.wr32(font_obj + 0x18u, cpu.rd32(meta + 8u));
    cpu.wr32(font_obj + 0x1cu, cpu.rd32(meta + 0x0cu));
    cpu.wr32(font_obj + 0x14u, cpu.rd32(meta + 0x10u));
    if (version != 0x00010000u)
    {
        cpu.r[0] = 0x80004005u;
        return cpu.pop32();
    }
    cpu.wr32(font_obj + 0x20u, cpu.rd32(meta + 0x14u));
    cpu.wr32(font_obj + 0x24u, meta + 0x18u);
    cpu.r[0] = 0;
    return cpu.pop32();
}

const char16_t* sprite_text(unsigned id)
{
    for (const auto& entry : k_greek_sprites)
        if (entry.id == id)
            return entry.text;
    return nullptr;
}

const std::vector<unsigned>& sprite_ids()
{
    static const auto ids = []
    {
        std::vector<unsigned> out;
        out.reserve(std::size(k_greek_sprites));
        for (const auto& entry : k_greek_sprites)
            out.push_back(entry.id);
        return out;
    }();
    return ids;
}

const char16_t* hd_sprite_text(unsigned id)
{
    for (const auto& entry : k_english_hd_sprites)
        if (entry.id == id)
            return entry.text;
    return nullptr;
}

const std::vector<unsigned>& hd_sprite_ids()
{
    static const auto ids = []
    {
        std::vector<unsigned> out;
        out.reserve(std::size(k_english_hd_sprites));
        for (const auto& entry : k_english_hd_sprites)
            out.push_back(entry.id);
        return out;
    }();
    return ids;
}

bool rasterize_sprite(const char16_t* text, unsigned src_w, unsigned src_h, const uint32_t* src_bgra,
                      std::vector<uint8_t>& out_bgra, unsigned& out_w, unsigned& out_h)
{
#ifndef _WIN32
    (void)text; (void)src_w; (void)src_h; (void)src_bgra; (void)out_bgra; (void)out_w; (void)out_h;
    return false;
#else
    if (!text || !src_w || !src_h || !src_bgra)
        return false;

    // 1. Inspect original sprite in top-down orientation (Xbox UI DDS textures are stored bottom-up).
    unsigned min_x = src_w, min_y = src_h, max_x = 0, max_y = 0;
    uint64_t sat_r = 0, sat_g = 0, sat_b = 0, sat_n = 0;
    uint64_t hi_r = 0, hi_g = 0, hi_b = 0, hi_n = 0;
    uint64_t all_r = 0, all_g = 0, all_b = 0, all_n = 0;
    uint64_t white_n = 0, dark_n = 0;

    for (unsigned y = 0; y < src_h; ++y)
    {
        const uint32_t* row = src_bgra + size_t(src_h - 1 - y) * src_w;
        for (unsigned x = 0; x < src_w; ++x)
        {
            const uint32_t p = row[x];
            const unsigned b = p & 0xffu;
            const unsigned g = (p >> 8) & 0xffu;
            const unsigned r = (p >> 16) & 0xffu;
            const unsigned a = (p >> 24) & 0xffu;
            if (a >= 32)
            {
                if (x < min_x) min_x = x;
                if (y < min_y) min_y = y;
                if (x > max_x) max_x = x;
                if (y > max_y) max_y = y;
            }
            if (a >= 140)
            {
                ++all_n;
                all_r += r; all_g += g; all_b += b;
                const unsigned mx = (std::max)({r, g, b});
                const unsigned mn = (std::min)({r, g, b});
                if (mx - mn >= 45)
                {
                    ++sat_n;
                    sat_r += r; sat_g += g; sat_b += b;
                }
                if (mn >= 210)
                    ++white_n;
                if (mx <= 65)
                    ++dark_n;
                if ((r + g + b) >= 360)
                {
                    ++hi_n;
                    hi_r += r; hi_g += g; hi_b += b;
                }
            }
        }
    }

    if (min_x > max_x || min_y > max_y || all_n == 0)
        return false;

    const unsigned ink_w = max_x - min_x + 1;
    const unsigned ink_h = max_y - min_y + 1;

    uint8_t fill_r = 255, fill_g = 255, fill_b = 255;
    bool has_outline = false;
    uint8_t out_r = 0, out_g = 0, out_b = 0;

    if (sat_n * 100 >= all_n * 14)
    {
        fill_r = uint8_t(sat_r / sat_n);
        fill_g = uint8_t(sat_g / sat_n);
        fill_b = uint8_t(sat_b / sat_n);
        if (white_n * 100 >= all_n * 8)
        {
            has_outline = true;
            out_r = out_g = out_b = 255;
        }
        else if (dark_n * 100 >= all_n * 12)
        {
            has_outline = true;
            out_r = out_g = out_b = 12;
        }
    }
    else
    {
        if (hi_n * 100 >= all_n * 20)
        {
            fill_r = uint8_t(hi_r / hi_n);
            fill_g = uint8_t(hi_g / hi_n);
            fill_b = uint8_t(hi_b / hi_n);
            if (dark_n * 100 >= all_n * 18)
            {
                has_outline = true;
                out_r = out_g = out_b = 12;
            }
        }
        else
        {
            fill_r = uint8_t(all_r / all_n);
            fill_g = uint8_t(all_g / all_n);
            fill_b = uint8_t(all_b / all_n);
        }
    }

    // 2. Choose 4x HD output dimensions (capped at 2048px per axis).
    const unsigned scale = (std::min)({4u, (std::max)(1u, 2048u / src_w), (std::max)(1u, 2048u / src_h)});
    out_w = src_w * scale;
    out_h = src_h * scale;

    const float box_x = float(min_x * scale);
    const float box_y = float(min_y * scale);
    const float box_w = float(ink_w * scale);
    const float box_h = float(ink_h * scale);

    // Count explicit lines to size typography cleanly.
    const auto* wtext = reinterpret_cast<const wchar_t*>(text);
    const UINT32 wlen = UINT32(std::char_traits<char16_t>::length(text));
    unsigned line_count = 1;
    for (UINT32 i = 0; i < wlen; ++i)
        if (wtext[i] == L'\n')
            ++line_count;

    // 3. Rasterize Greek text mask at target height, scaling cleanly to match the original ink box.
    const float outline_r = has_outline
        ? std::clamp(box_h / float(line_count) * (out_r > 128 ? 0.115f : 0.075f), 2.f, 12.f)
        : 0.f;
    const float avail_w = (std::max)(4.f, box_w - outline_r * 2.f);
    const float avail_h = (std::max)(4.f, box_h - outline_r * 2.f);
    const float base_size = (avail_h / float(line_count)) * (line_count > 1 ? 0.95f : 1.35f);
    const DWRITE_FONT_WEIGHT weight = line_count > 1 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_EXTRA_BOLD;

    int mask_w = 0, mask_h = 0;
    float adv = 0.f;
    std::vector<uint8_t> mask;
    if (!rasterize_alpha_mask(wtext, wlen, base_size, weight, 4096.f,
                              DWRITE_TEXT_ALIGNMENT_CENTER, mask_w, mask_h, adv, mask))
        return false;

    // Find tight non-zero ink bounds inside the DirectWrite mask.
    int mx0 = mask_w, my0 = mask_h, mx1 = -1, my1 = -1;
    for (int y = 0; y < mask_h; ++y)
    {
        for (int x = 0; x < mask_w; ++x)
        {
            if (mask[size_t(y) * mask_w + x] >= 8)
            {
                if (x < mx0) mx0 = x;
                if (y < my0) my0 = y;
                if (x > mx1) mx1 = x;
                if (y > my1) my1 = y;
            }
        }
    }
    if (mx0 > mx1 || my0 > my1)
        return false;

    const float tight_w = float(mx1 - mx0 + 1);
    const float tight_h = float(my1 - my0 + 1);

    // Fill the original sprite's ink height cleanly and condense horizontally only if needed.
    const float fit_y = avail_h / tight_h;
    const float fit_x = avail_w / tight_w;
    const float scale_y = (std::min)(fit_y, (std::max)(fit_x, fit_y * 0.78f));
    const float scale_x = (std::min)(fit_x, scale_y);

    const float dst_w_f = tight_w * scale_x;
    const float dst_h_f = tight_h * scale_y;
    const float dst_x0 = box_x + (box_w - dst_w_f) * 0.5f;
    const float dst_y0 = box_y + (box_h - dst_h_f) * 0.5f;

    // Resample tight mask into top-down canvas alpha buffer.
    std::vector<uint8_t> fill_alpha(size_t(out_w) * out_h, 0);
    const int iy0 = (std::max)(0, int(std::floor(dst_y0)));
    const int iy1 = (std::min)(int(out_h) - 1, int(std::ceil(dst_y0 + dst_h_f)));
    const int ix0 = (std::max)(0, int(std::floor(dst_x0)));
    const int ix1 = (std::min)(int(out_w) - 1, int(std::ceil(dst_x0 + dst_w_f)));

    auto sample_mask = [&](float sx, float sy) -> uint8_t
    {
        if (sx < 0.f || sy < 0.f || sx > float(mask_w - 1) || sy > float(mask_h - 1))
            return 0;
        const int x0 = int(sx);
        const int y0 = int(sy);
        const int x1 = (std::min)(x0 + 1, mask_w - 1);
        const int y1 = (std::min)(y0 + 1, mask_h - 1);
        const float fx = sx - float(x0);
        const float fy = sy - float(y0);
        const float v00 = float(mask[size_t(y0) * mask_w + x0]);
        const float v10 = float(mask[size_t(y0) * mask_w + x1]);
        const float v01 = float(mask[size_t(y1) * mask_w + x0]);
        const float v11 = float(mask[size_t(y1) * mask_w + x1]);
        const float v = (v00 * (1.f - fx) + v10 * fx) * (1.f - fy) + (v01 * (1.f - fx) + v11 * fx) * fy;
        return uint8_t(std::clamp(int(std::round(v)), 0, 255));
    };

    for (int y = iy0; y <= iy1; ++y)
    {
        const float sy = float(my0) + (float(y) - dst_y0) / scale_y;
        for (int x = ix0; x <= ix1; ++x)
        {
            const float sx = float(mx0) + (float(x) - dst_x0) / scale_x;
            fill_alpha[size_t(y) * out_w + x] = sample_mask(sx, sy);
        }
    }

    // Optional circular outline dilation around fill_alpha.
    std::vector<uint8_t> outline_alpha;
    if (has_outline)
    {
        outline_alpha.assign(size_t(out_w) * out_h, 0);
        const int rad = (std::max)(1, int(std::ceil(outline_r)));
        std::vector<std::pair<int, int>> offsets;
        for (int dy = -rad; dy <= rad; ++dy)
            for (int dx = -rad; dx <= rad; ++dx)
                if (float(dx * dx + dy * dy) <= (outline_r + 0.35f) * (outline_r + 0.35f))
                    offsets.emplace_back(dx, dy);

        const int oy0 = (std::max)(0, iy0 - rad);
        const int oy1 = (std::min)(int(out_h) - 1, iy1 + rad);
        const int ox0 = (std::max)(0, ix0 - rad);
        const int ox1 = (std::min)(int(out_w) - 1, ix1 + rad);
        for (int y = oy0; y <= oy1; ++y)
        {
            for (int x = ox0; x <= ox1; ++x)
            {
                uint8_t best = 0;
                for (const auto& [dx, dy] : offsets)
                {
                    const int sx = x + dx;
                    const int sy = y + dy;
                    if (sx >= 0 && sx < int(out_w) && sy >= 0 && sy < int(out_h))
                    {
                        const uint8_t a = fill_alpha[size_t(sy) * out_w + sx];
                        if (a > best)
                        {
                            best = a;
                            if (best == 255) break;
                        }
                    }
                }
                outline_alpha[size_t(y) * out_w + x] = best;
            }
        }
    }

    // 4. Composite fill over outline and store bottom-up in BGRA to match Xbox UI DDS V coordinates.
    out_bgra.assign(size_t(out_w) * out_h * 4, 0);
    for (unsigned y = 0; y < out_h; ++y)
    {
        uint8_t* dst = out_bgra.data() + size_t(out_h - 1 - y) * out_w * 4;
        for (unsigned x = 0; x < out_w; ++x)
        {
            const float fa = float(fill_alpha[size_t(y) * out_w + x]) / 255.f;
            const float oa = has_outline ? float(outline_alpha[size_t(y) * out_w + x]) / 255.f : 0.f;
            const float out_a = fa + oa * (1.f - fa);
            if (out_a <= 0.001f)
                continue;
            const float r = (fill_r * fa + out_r * oa * (1.f - fa)) / out_a;
            const float g = (fill_g * fa + out_g * oa * (1.f - fa)) / out_a;
            const float b = (fill_b * fa + out_b * oa * (1.f - fa)) / out_a;
            dst[x * 4 + 0] = uint8_t(std::clamp(int(std::round(b)), 0, 255));
            dst[x * 4 + 1] = uint8_t(std::clamp(int(std::round(g)), 0, 255));
            dst[x * 4 + 2] = uint8_t(std::clamp(int(std::round(r)), 0, 255));
            dst[x * 4 + 3] = uint8_t(std::clamp(int(std::round(out_a * 255.f)), 0, 255));
        }
    }
    return true;
#endif
}

bool rasterize_text_mask(const char16_t* text, float font_size, bool extra_bold,
                         int& out_w, int& out_h, std::vector<uint8_t>& out_alpha)
{
#ifndef _WIN32
    (void)text; (void)font_size; (void)extra_bold; (void)out_w; (void)out_h; (void)out_alpha;
    return false;
#else
    if (!text)
        return false;
    const auto* wtext = reinterpret_cast<const wchar_t*>(text);
    const UINT32 wlen = UINT32(std::char_traits<char16_t>::length(text));
    if (wlen == 0)
        return false;
    float adv = 0.f;
    return rasterize_alpha_mask(wtext, wlen, font_size,
                                extra_bold ? DWRITE_FONT_WEIGHT_EXTRA_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                4096.f, DWRITE_TEXT_ALIGNMENT_CENTER, out_w, out_h, adv, out_alpha);
#endif
}
} // namespace sgt::greek

#include <nekomote/asset_io/read_only_file.hpp>
#include <nekomote/ui/font.hpp>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>
#pragma GCC diagnostic pop

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwrite.h>

namespace nekomote::ui
{

namespace
{

std::filesystem::path utf8_to_path(std::string_view utf8)
{
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

template <typename T>
struct ComPtr
{
    T* ptr{nullptr};
    ~ComPtr()
    {
        if (ptr)
            ptr->Release();
    }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : ptr(std::exchange(other.ptr, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept
    {
        if (this != &other)
        {
            if (ptr)
                ptr->Release();
            ptr = std::exchange(other.ptr, nullptr);
        }
        return *this;
    }
    T** put() noexcept
    {
        if (ptr)
        {
            ptr->Release();
            ptr = nullptr;
        }
        return &ptr;
    }
    T* operator->() const noexcept
    {
        return ptr;
    }
    explicit operator bool() const noexcept
    {
        return ptr != nullptr;
    }
};

std::string wide_to_utf8(const wchar_t* wide, UINT32 length)
{
    if (!wide || length == 0)
        return {};
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(length), nullptr, 0,
                                             nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(length), out.data(), needed, nullptr,
                          nullptr);
    return out;
}

struct WinFontCandidate
{
    std::string path;
    int index{0};
};

bool extract_font_file(IDWriteFont* font, WinFontCandidate& out)
{
    if (!font)
        return false;
    ComPtr<IDWriteFontFace> face;
    if (FAILED(font->CreateFontFace(face.put())) || !face)
        return false;
    UINT32 file_count = 0;
    if (FAILED(face->GetFiles(&file_count, nullptr)) || file_count != 1)
        return false;
    ComPtr<IDWriteFontFile> file;
    if (FAILED(face->GetFiles(&file_count, file.put())) || !file)
        return false;
    const void* ref_key = nullptr;
    UINT32 ref_key_size = 0;
    if (FAILED(file->GetReferenceKey(&ref_key, &ref_key_size)))
        return false;
    ComPtr<IDWriteFontFileLoader> loader;
    if (FAILED(file->GetLoader(loader.put())) || !loader)
        return false;
    ComPtr<IDWriteLocalFontFileLoader> local_loader;
    if (FAILED(loader->QueryInterface(__uuidof(IDWriteLocalFontFileLoader),
                                      reinterpret_cast<void**>(local_loader.put()))) ||
        !local_loader)
        return false;
    UINT32 path_len = 0;
    if (FAILED(local_loader->GetFilePathLengthFromKey(ref_key, ref_key_size, &path_len)) ||
        path_len == 0)
        return false;
    std::vector<wchar_t> wide_path(static_cast<std::size_t>(path_len) + 1, L'\0');
    if (FAILED(local_loader->GetFilePathFromKey(ref_key, ref_key_size, wide_path.data(),
                                                path_len + 1)))
        return false;
    out.path = wide_to_utf8(wide_path.data(), path_len);
    out.index = static_cast<int>(face->GetIndex() & 0xffffu);
    return !out.path.empty();
}

ComPtr<IDWriteFontCollection> get_dwrite_system_collection(std::string& error)
{
    ComPtr<IDWriteFactory> factory;
    if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(factory.put()))) ||
        !factory)
    {
        error = "DirectWrite factory initialization failed";
        return {};
    }
    ComPtr<IDWriteFontCollection> collection;
    if (FAILED(factory->GetSystemFontCollection(collection.put(), FALSE)) || !collection)
    {
        error = "DirectWrite system font collection query failed";
        return {};
    }
    return collection;
}

constexpr const wchar_t* kPreferredWinFamilies[] = {
    L"Microsoft YaHei UI", L"Microsoft YaHei", L"Noto Sans CJK SC",
    L"Source Han Sans SC", L"SimHei",          L"Segoe UI",
    L"Arial"};

unsigned int decode_utf8(const char*& p)
{
    const auto c = static_cast<unsigned char>(*p++);
    if (c < 0x80)
        return c;
    if (c < 0xC0)
        return 0;
    if (c < 0xE0)
    {
        unsigned int cp = (c & 0x1F) << 6;
        if (*p)
            cp |= static_cast<unsigned char>(*p++) & 0x3F;
        return cp;
    }
    if (c < 0xF0)
    {
        unsigned int cp = (c & 0x0F) << 12;
        if (*p)
            cp |= (static_cast<unsigned char>(*p++) & 0x3F) << 6;
        if (*p)
            cp |= static_cast<unsigned char>(*p++) & 0x3F;
        return cp;
    }
    unsigned int cp = (c & 0x07) << 18;
    if (*p)
        cp |= (static_cast<unsigned char>(*p++) & 0x3F) << 12;
    if (*p)
        cp |= (static_cast<unsigned char>(*p++) & 0x3F) << 6;
    if (*p)
        cp |= static_cast<unsigned char>(*p++) & 0x3F;
    return cp;
}

} // namespace

struct FontMetrics::FontInfo
{
    asset_io::ReadOnlyFile file;
    stbtt_fontinfo value{};
    std::string path;
    int index;
    FontInfo(const std::string& source, int face_index)
        : file(utf8_to_path(source)), path(source), index(face_index)
    {
    }
};

FontMetrics::FontMetrics() = default;
FontMetrics::~FontMetrics() = default;

bool FontMetrics::load_face(const std::string& path, int index)
{
    try
    {
        auto candidate = std::make_unique<FontInfo>(path, index);
        const auto bytes = candidate->file.bytes();
        if (bytes.size() < 12)
        {
            last_error_ = path + ": font file is too short";
            return false;
        }
        const int offset = stbtt_GetFontOffsetForIndex(bytes.data(), index);
        if (offset < 0 || !stbtt_InitFont(&candidate->value, bytes.data(), offset))
        {
            last_error_ =
                path + " (face " + std::to_string(index) + "): unsupported font format or face";
            return false;
        }
        font_faces_.push_back(std::move(candidate));
        return true;
    }
    catch (const std::runtime_error& error)
    {
        last_error_ = path + ": " + error.what();
        return false;
    }
}

bool FontMetrics::init(const std::string& font_path, float pixel_height)
{
    initialized_ = false;
    glyphs_.clear();
    pack_x_ = pack_y_ = pack_row_height_ = 0;
    texture_width_ = texture_height_ = 1024;
    font_faces_.clear();
    last_error_.clear();
    system_fallback_ = font_path.empty();
    if (!system_fallback_)
    {
        if (!load_face(font_path, 0))
            return false;
    }
    else
    {
        std::string first_failure;
        auto collection = get_dwrite_system_collection(last_error_);
        if (!collection)
            return false;
        const auto try_family = [&](IDWriteFontFamily* family, bool require_zh_cn) -> bool
        {
            if (!family)
                return false;
            ComPtr<IDWriteFont> font;
            if (FAILED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_REGULAR,
                                                    DWRITE_FONT_STRETCH_NORMAL,
                                                    DWRITE_FONT_STYLE_NORMAL, font.put())) ||
                !font)
                return false;
            if (require_zh_cn)
            {
                for (const UINT32 cp : {0x0041u, 0x6c49u, 0x5b57u})
                {
                    BOOL has = FALSE;
                    if (FAILED(font->HasCharacter(cp, &has)) || !has)
                        return false;
                }
            }
            WinFontCandidate candidate;
            if (!extract_font_file(font.ptr, candidate))
                return false;
            if (load_face(candidate.path, candidate.index))
                return true;
            if (first_failure.empty())
                first_failure = last_error_;
            return false;
        };
        for (const bool require_zh_cn : {true, false})
        {
            for (const wchar_t* name : kPreferredWinFamilies)
            {
                UINT32 idx = 0;
                BOOL exists = FALSE;
                if (FAILED(collection->FindFamilyName(name, &idx, &exists)) || !exists)
                    continue;
                ComPtr<IDWriteFontFamily> family;
                if (SUCCEEDED(collection->GetFontFamily(idx, family.put())) &&
                    try_family(family.ptr, require_zh_cn))
                    break;
            }
            if (!font_faces_.empty())
                break;
        }
        if (font_faces_.empty())
        {
            const UINT32 count = collection->GetFontFamilyCount();
            for (UINT32 i = 0; i < count; ++i)
            {
                ComPtr<IDWriteFontFamily> family;
                if (SUCCEEDED(collection->GetFontFamily(i, family.put())) &&
                    try_family(family.ptr, false))
                    break;
            }
        }
        if (font_faces_.empty())
        {
            last_error_ = "DirectWrite found no loadable outline font";
            if (!first_failure.empty())
                last_error_ += "; first candidate: " + first_failure;
            return false;
        }
    }
    last_error_.clear();
    auto* info = &font_faces_.front()->value;
    int descent, line_gap;
    stbtt_GetFontVMetrics(info, &ascent_, &descent, &line_gap);
    pixel_height_ = pixel_height;
    scale_ = stbtt_ScaleForPixelHeight(info, pixel_height);
    initialized_ = true;
    return true;
}

bool FontMetrics::prepare_text(const char* text)
{
    if (!initialized_ || !text)
    {
        last_error_ = "font is not initialized or text is null";
        return false;
    }
    last_error_.clear();
    std::vector<unsigned int> codepoints;
    for (auto* p = text; *p;)
        if (const auto cp = decode_utf8(p))
            codepoints.push_back(cp);
    std::sort(codepoints.begin(), codepoints.end());
    codepoints.erase(std::unique(codepoints.begin(), codepoints.end()), codepoints.end());
    std::vector<unsigned int> missing;
    for (const auto cp : codepoints)
        if (stbtt_FindGlyphIndex(&font_for_codepoint(cp).value, static_cast<int>(cp)) == 0)
            missing.push_back(cp);
    if (system_fallback_ && !missing.empty())
    {
        auto collection = get_dwrite_system_collection(last_error_);
        if (!collection)
            return false;
        const auto try_fallback_family = [&](IDWriteFontFamily* family)
        {
            if (!family || missing.empty())
                return;
            ComPtr<IDWriteFont> font;
            if (FAILED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_REGULAR,
                                                    DWRITE_FONT_STRETCH_NORMAL,
                                                    DWRITE_FONT_STYLE_NORMAL, font.put())) ||
                !font)
                return;
            bool covers_any = false;
            for (const auto cp : missing)
            {
                BOOL has = FALSE;
                if (SUCCEEDED(font->HasCharacter(cp, &has)) && has)
                {
                    covers_any = true;
                    break;
                }
            }
            if (!covers_any)
                return;
            WinFontCandidate candidate;
            if (!extract_font_file(font.ptr, candidate))
                return;
            const auto already_loaded = std::any_of(
                font_faces_.begin(), font_faces_.end(), [&](const auto& face)
                { return face->path == candidate.path && face->index == candidate.index; });
            if (already_loaded || !load_face(candidate.path, candidate.index))
                return;
            const auto before = missing.size();
            const auto* info = &font_faces_.back()->value;
            std::erase_if(missing,
                          [&](const auto cp)
                          {
                              if (stbtt_FindGlyphIndex(info, static_cast<int>(cp)) == 0)
                                  return false;
                              glyphs_.erase(cp);
                              return true;
                          });
            if (before == missing.size())
                font_faces_.pop_back();
        };
        for (const wchar_t* name : kPreferredWinFamilies)
        {
            if (missing.empty())
                break;
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (FAILED(collection->FindFamilyName(name, &idx, &exists)) || !exists)
                continue;
            ComPtr<IDWriteFontFamily> family;
            if (SUCCEEDED(collection->GetFontFamily(idx, family.put())))
                try_fallback_family(family.ptr);
        }
        const UINT32 count = collection->GetFontFamilyCount();
        for (UINT32 i = 0; i < count && !missing.empty(); ++i)
        {
            ComPtr<IDWriteFontFamily> family;
            if (SUCCEEDED(collection->GetFontFamily(i, family.put())))
                try_fallback_family(family.ptr);
        }
    }
    last_error_.clear();
    for (const auto cp : codepoints)
        ensure_char(cp);
    return true;
}

const FontMetrics::FontInfo& FontMetrics::font_for_codepoint(unsigned int codepoint) const
{
    if (const auto cached = glyphs_.find(codepoint); cached != glyphs_.end())
        return *cached->second.face;
    for (const auto& face : font_faces_)
        if (stbtt_FindGlyphIndex(&face->value, static_cast<int>(codepoint)) != 0)
            return *face;
    return *font_faces_.front();
}

void FontMetrics::render_glyph_bitmap(const Glyph& glyph, std::vector<unsigned char>& bitmap)
{
    const auto* info = &font_for_codepoint(glyph.codepoint).value;
    const float scale = stbtt_ScaleForPixelHeight(info, pixel_height_);
    bitmap.resize(static_cast<std::size_t>(glyph.atlas_w * glyph.atlas_h));
    stbtt_MakeCodepointBitmap(info, bitmap.data(), glyph.atlas_w, glyph.atlas_h, glyph.atlas_w,
                              scale, scale, glyph.codepoint);
}

void FontMetrics::rerasterize_cached_glyphs()
{
    if (!on_glyph_added)
        return;
    std::vector<unsigned char> bitmap;
    for (const auto& [cp, prepared] : glyphs_)
    {
        (void)cp;
        render_glyph_bitmap(prepared.value, bitmap);
        on_glyph_added(prepared.value, bitmap.data());
    }
}

void FontMetrics::ensure_char(unsigned int codepoint)
{
    if (glyphs_.count(codepoint))
        return;
    const auto& face = font_for_codepoint(codepoint);
    const auto* info = &face.value;
    const float scale = stbtt_ScaleForPixelHeight(info, pixel_height_);
    int x0, y0, x1, y1;
    stbtt_GetCodepointBitmapBox(info, codepoint, scale, scale, &x0, &y0, &x1, &y1);
    const int w = std::max(1, x1 - x0);
    const int h = std::max(1, y1 - y0);
    if (pack_x_ + w > texture_width_)
    {
        pack_x_ = 0;
        pack_y_ += pack_row_height_ + 2;
        pack_row_height_ = 0;
    }
    if (pack_y_ + h > texture_height_)
    {
        texture_width_ *= 2;
        texture_height_ *= 2;
        if (on_atlas_resized)
            on_atlas_resized(texture_width_, texture_height_);
        rerasterize_cached_glyphs();
    }
    Glyph glyph{};
    glyph.codepoint = codepoint;
    glyph.x0 = x0;
    glyph.y0 = y0;
    glyph.x1 = x1;
    glyph.y1 = y1;
    glyph.atlas_x = pack_x_;
    glyph.atlas_y = pack_y_;
    glyph.atlas_w = w;
    glyph.atlas_h = h;
    int advance_width, left_side_bearing;
    stbtt_GetCodepointHMetrics(info, codepoint, &advance_width, &left_side_bearing);
    glyph.advance = static_cast<float>(advance_width) * scale;
    std::vector<unsigned char> bitmap;
    render_glyph_bitmap(glyph, bitmap);
    if (on_glyph_added)
        on_glyph_added(glyph, bitmap.data());
    glyphs_[codepoint] = {glyph, &face};
    pack_x_ += w + 2;
    pack_row_height_ = std::max(pack_row_height_, h);
}

float FontMetrics::text_width(const char* text, float size)
{
    if (!initialized_ || !text)
        return 0;
    const float eff_size = size * 1.30f;
    const float size_ratio = eff_size / pixel_height_;
    float width = 0;
    for (const auto* p = text; *p;)
    {
        const unsigned int cp = decode_utf8(p);
        if (cp == 0)
            continue;
        if (const auto cached = glyphs_.find(cp); cached != glyphs_.end())
        {
            width += cached->second.value.advance * size_ratio;
            continue;
        }
        const auto* info = &font_for_codepoint(cp).value;
        const float scale = stbtt_ScaleForPixelHeight(info, eff_size);
        int advance, lsb;
        stbtt_GetCodepointHMetrics(info, cp, &advance, &lsb);
        width += static_cast<float>(advance) * scale;
    }
    return width;
}

void FontMetrics::draw_text(std::vector<float>& vertices, std::vector<float>& uvs, float x, float y,
                            const char* text, float size)
{
    if (!initialized_ || !text)
        return;
    std::size_t glyph_count = 0;
    for (const auto* p = text; *p;)
    {
        const auto codepoint = decode_utf8(p);
        if (codepoint)
        {
            ensure_char(codepoint);
            ++glyph_count;
        }
    }
    if (glyph_count == 0)
        return;

    const auto reserve_quads = [glyph_count](std::vector<float>& data)
    {
        const auto required = data.size() + glyph_count * 12;
        if (required > data.capacity())
            data.reserve(std::max(required, data.capacity() * 2));
    };
    reserve_quads(vertices);
    reserve_quads(uvs);

    const float eff_size = size * 1.30f;
    const float size_ratio = eff_size / pixel_height_;
    const float baseline = y + static_cast<float>(ascent_) * scale_ * size_ratio;
    const float inv_tw = 1.0f / static_cast<float>(texture_width_);
    const float inv_th = 1.0f / static_cast<float>(texture_height_);
    float pen_x = x;

    for (const auto* p = text; *p;)
    {
        const unsigned int cp = decode_utf8(p);
        if (cp == 0)
            continue;
        const auto it = glyphs_.find(cp);
        if (it == glyphs_.end())
            continue;
        const auto& g = it->second.value;
        const float gx0 = pen_x + static_cast<float>(g.x0) * size_ratio;
        const float gy0 = baseline + static_cast<float>(g.y0) * size_ratio;
        const float gx1 = gx0 + static_cast<float>(g.atlas_w) * size_ratio;
        const float gy1 = gy0 + static_cast<float>(g.atlas_h) * size_ratio;
        const float tx0 = static_cast<float>(g.atlas_x) * inv_tw;
        const float ty0 = static_cast<float>(g.atlas_y) * inv_th;
        const float tx1 = static_cast<float>(g.atlas_x + g.atlas_w) * inv_tw;
        const float ty1 = static_cast<float>(g.atlas_y + g.atlas_h) * inv_th;
        vertices.insert(vertices.end(),
                        {gx0, gy0, gx1, gy0, gx1, gy1, gx0, gy0, gx1, gy1, gx0, gy1});
        uvs.insert(uvs.end(), {tx0, ty0, tx1, ty0, tx1, ty1, tx0, ty0, tx1, ty1, tx0, ty1});
        pen_x += g.advance * size_ratio;
    }
}

} // namespace nekomote::ui

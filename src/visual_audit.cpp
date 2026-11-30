#include "migratool/visual_audit.hpp"
#include <wincodec.h>
#include <objbase.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace mt {
namespace {

struct ComInitGuard {
    bool should_uninit = false;
    ComInitGuard() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            // Thread already initialized COM (e.g. STA on Win32 GUI thread); WIC works fine without uninit.
            should_uninit = false;
        }
    }
    ~ComInitGuard() {
        if (should_uninit) CoUninitialize();
    }
};

template <typename T>
struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
    T** put() {
        reset();
        return &p;
    }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

struct BgraImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels; // BGRA, 4 bytes per pixel
};

BgraImage load_wic_bgra(IWICImagingFactory* factory, const fs::path& path, uint32_t max_thumb_w = 0, uint32_t max_thumb_h = 0) {
    ComPtr<IWICBitmapDecoder> decoder;
    const std::wstring wpath = native_path(path);
    HRESULT hr = factory->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put());
    if (FAILED(hr) || !decoder) {
        throw std::runtime_error("WIC_DECODE_FAILED: no se pudo abrir imagen " + path_text(path));
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.put());
    if (FAILED(hr) || !frame) {
        throw std::runtime_error("WIC_FRAME_FAILED: " + path_text(path));
    }

    uint32_t orig_w = 0, orig_h = 0;
    frame->GetSize(&orig_w, &orig_h);
    if (orig_w == 0 || orig_h == 0 || orig_w > 32768 || orig_h > 32768) {
        throw std::runtime_error("WIC_INVALID_DIMENSIONS: " + path_text(path));
    }

    ComPtr<IWICBitmapSource> src_iface;
    uint32_t out_w = orig_w, out_h = orig_h;
    if (max_thumb_w > 0 && max_thumb_h > 0 && (orig_w > max_thumb_w || orig_h > max_thumb_h)) {
        const double sx = static_cast<double>(max_thumb_w) / static_cast<double>(orig_w);
        const double sy = static_cast<double>(max_thumb_h) / static_cast<double>(orig_h);
        const double sc = std::min(sx, sy);
        out_w = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(orig_w * sc)));
        out_h = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(orig_h * sc)));
        ComPtr<IWICBitmapScaler> scaler;
        hr = factory->CreateBitmapScaler(scaler.put());
        if (FAILED(hr) || !scaler) throw std::runtime_error("WIC_SCALER_CREATE_FAILED");
        hr = scaler->Initialize(frame.p, out_w, out_h, WICBitmapInterpolationModeFant);
        if (FAILED(hr)) throw std::runtime_error("WIC_SCALER_INIT_FAILED");
        scaler->QueryInterface(IID_PPV_ARGS(src_iface.put()));
    } else {
        frame->QueryInterface(IID_PPV_ARGS(src_iface.put()));
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.put());
    if (FAILED(hr) || !converter) throw std::runtime_error("WIC_CONVERTER_CREATE_FAILED");
    hr = converter->Initialize(src_iface.p, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) throw std::runtime_error("WIC_CONVERTER_INIT_FAILED");

    BgraImage img;
    img.width = out_w;
    img.height = out_h;
    const uint32_t stride = out_w * 4;
    img.pixels.resize(static_cast<size_t>(stride) * out_h);
    hr = converter->CopyPixels(nullptr, stride, static_cast<UINT>(img.pixels.size()), img.pixels.data());
    if (FAILED(hr)) throw std::runtime_error("WIC_COPY_PIXELS_FAILED");
    return img;
}

void save_wic_png(IWICImagingFactory* factory, const fs::path& out_path, const BgraImage& img) {
    std::error_code ec;
    if (out_path.has_parent_path()) {
        fs::create_directories(native_path(out_path.parent_path()), ec);
    }
    ComPtr<IWICStream> stream;
    HRESULT hr = factory->CreateStream(stream.put());
    if (FAILED(hr) || !stream) throw std::runtime_error("WIC_STREAM_CREATE_FAILED");
    const std::wstring wout = native_path(out_path);
    hr = stream->InitializeFromFilename(wout.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) throw std::runtime_error("WIC_STREAM_OPEN_FAILED: " + path_text(out_path));

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put());
    if (FAILED(hr) || !encoder) throw std::runtime_error("WIC_PNG_ENCODER_FAILED");
    hr = encoder->Initialize(stream.p, WICBitmapEncoderNoCache);
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_ENCODER_INIT_FAILED");

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(frame.put(), nullptr);
    if (FAILED(hr) || !frame) throw std::runtime_error("WIC_PNG_FRAME_FAILED");
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_FRAME_INIT_FAILED");
    hr = frame->SetSize(img.width, img.height);
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_SET_SIZE_FAILED");
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_SET_FMT_FAILED");
    hr = frame->WritePixels(img.height, img.width * 4, static_cast<UINT>(img.pixels.size()),
                            const_cast<BYTE*>(img.pixels.data()));
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_WRITE_FAILED");
    hr = frame->Commit();
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_FRAME_COMMIT_FAILED");
    hr = encoder->Commit();
    if (FAILED(hr)) throw std::runtime_error("WIC_PNG_COMMIT_FAILED");
}

void draw_rect_border(BgraImage& canvas, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                      uint8_t b, uint8_t g, uint8_t r, uint32_t thickness = 2) {
    auto put_px = [&](uint32_t x, uint32_t y) {
        if (x >= canvas.width || y >= canvas.height) return;
        size_t off = (static_cast<size_t>(y) * canvas.width + x) * 4;
        canvas.pixels[off + 0] = b;
        canvas.pixels[off + 1] = g;
        canvas.pixels[off + 2] = r;
        canvas.pixels[off + 3] = 255;
    };
    for (uint32_t t = 0; t < thickness; ++t) {
        for (uint32_t x = x0; x < x0 + w; ++x) {
            put_px(x, y0 + t);
            if (y0 + h > t) put_px(x, y0 + h - 1 - t);
        }
        for (uint32_t y = y0; y < y0 + h; ++y) {
            put_px(x0 + t, y);
            if (x0 + w > t) put_px(x0 + w - 1 - t, y);
        }
    }
}

fs::path resolve_image_path(const std::optional<Project>& p, const std::string& raw, bool allow_write = false) {
    if (raw.empty()) throw std::runtime_error("VISUAL_AUDIT_EMPTY_PATH");
    if (p.has_value()) {
        return p->resolve_confined(raw, /*allow_state_dir=*/true, nullptr, nullptr, false, false);
    }
    fs::path cand(wide(raw));
    if (!cand.is_absolute()) cand = fs::current_path() / cand;
    std::error_code ec;
    fs::path norm = fs::weakly_canonical(cand, ec);
    if (ec) norm = cand.lexically_normal();
    if (!allow_write && !fs::is_regular_file(native_path(norm), ec)) {
        throw std::runtime_error("IMAGE_NOT_FOUND: " + raw);
    }
    return norm;
}

} // namespace

Json tool_visual_audit(const std::optional<Project>& p, Database* /*db*/, const Json& args, Cancel* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    ComInitGuard com;
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put()));
    if (FAILED(hr) || !factory) {
        throw std::runtime_error("WIC_FACTORY_INIT_FAILED");
    }

    Json raw_images = Json::array();
    if (args.contains("images") && args["images"].is_array()) raw_images = args["images"];
    else if (args.contains("paths") && args["paths"].is_array()) raw_images = args["paths"];
    else if (args.contains("items") && args["items"].is_array()) raw_images = args["items"];
    else if (args.contains("dir") && args["dir"].is_string()) {
        const fs::path dpath = p.has_value()
            ? p->resolve_confined(args["dir"].get<std::string>(), true, nullptr, nullptr, true, false)
            : fs::path(wide(args["dir"].get<std::string>()));
        std::error_code ec;
        std::vector<fs::path> found;
        for (const auto& entry : fs::directory_iterator(native_path(dpath), ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = entry.path().extension().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".webp") {
                found.push_back(entry.path());
            }
        }
        std::sort(found.begin(), found.end());
        const size_t lim = static_cast<size_t>(std::clamp(args.value("limit", 64), 1, 256));
        for (size_t i = 0; i < found.size() && i < lim; ++i) {
            raw_images.push_back(path_text(found[i]));
        }
    }
    if (raw_images.empty()) {
        throw std::runtime_error("visual_audit requiere images[], paths[] o dir con imágenes (.png/.jpg/.bmp/.webp)");
    }
    if (raw_images.size() > 256) {
        throw std::runtime_error("visual_audit soporta hasta 256 imágenes por lote");
    }

    const int channel_tol = std::clamp(args.value("channel_tolerance", 2), 0, 64);
    const std::string baseline_dir_str = args.value("baseline_dir", "");
    std::optional<fs::path> baseline_dir;
    if (!baseline_dir_str.empty()) {
        baseline_dir = p.has_value()
            ? p->resolve_confined(baseline_dir_str, true, nullptr, nullptr, true, false)
            : fs::path(wide(baseline_dir_str));
    }
    const Json baselines_map = args.value("baselines", Json::object());
    const std::string contact_sheet_out_str = args.value("contact_sheet_out", "");
    const bool make_sheet = !contact_sheet_out_str.empty();
    const uint32_t sheet_cols = static_cast<uint32_t>(std::clamp(args.value("cols", 4), 1, 12));
    const uint32_t thumb_w = static_cast<uint32_t>(std::clamp(args.value("thumb_width", 320), 64, 1024));
    const uint32_t thumb_h = static_cast<uint32_t>(std::clamp(args.value("thumb_height", 200), 64, 1024));
    const uint32_t pad = static_cast<uint32_t>(std::clamp(args.value("padding", 12), 2, 48));

    struct AuditedCell {
        fs::path abs_path;
        std::string label;
        std::string status;
        bool flagged = false;
    };
    std::vector<AuditedCell> sheet_cells;
    Json items = Json::array();
    int identical_count = 0;
    int changed_count = 0;
    int blank_count = 0;
    int64_t total_original_bytes = 0;

    for (size_t i = 0; i < raw_images.size(); ++i) {
        if (cancel && cancel->requested) throw std::runtime_error("CANCELLED");
        std::string raw_p;
        std::string explicit_base;
        if (raw_images[i].is_string()) {
            raw_p = raw_images[i].get<std::string>();
        } else if (raw_images[i].is_object()) {
            raw_p = raw_images[i].value("path", raw_images[i].value("image", ""));
            explicit_base = raw_images[i].value("baseline", "");
        }
        const fs::path abs_p = resolve_image_path(p, raw_p, false);
        std::error_code ec;
        const int64_t fbytes = static_cast<int64_t>(fs::file_size(native_path(abs_p), ec));
        total_original_bytes += fbytes;
        const std::string cur_sha = hash_file(abs_p);

        // Locate optional baseline image
        std::optional<fs::path> base_p;
        if (!explicit_base.empty()) {
            base_p = resolve_image_path(p, explicit_base, false);
        } else if (baselines_map.is_object() && baselines_map.contains(raw_p) && baselines_map[raw_p].is_string()) {
            base_p = resolve_image_path(p, baselines_map[raw_p].get<std::string>(), false);
        } else if (baseline_dir.has_value()) {
            const fs::path cand = *baseline_dir / abs_p.filename();
            if (fs::is_regular_file(native_path(cand), ec)) base_p = cand;
        }

        // Fast SHA-256 skip if byte-identical to baseline!
        std::string status = "INSPECTED";
        bool flagged = false;
        double diff_pct = 0.0;
        int64_t diff_pixels = 0;
        int max_channel_delta = 0;
        Json diff_bbox = nullptr;
        bool has_baseline = base_p.has_value();
        std::string base_sha;

        if (base_p.has_value()) {
            base_sha = hash_file(*base_p);
            if (base_sha == cur_sha) {
                status = "IDENTICAL_TO_BASELINE";
                ++identical_count;
            }
        }

        BgraImage img = load_wic_bgra(factory.p, abs_p);

        // Luminance & color diversity analysis (sampled stride for huge 4K images, exact on <= 1MP)
        const uint64_t total_px = static_cast<uint64_t>(img.width) * img.height;
        const uint32_t step = (total_px > 1000000ULL) ? 4u : 1u;
        double sum_l = 0.0, sum_l2 = 0.0;
        uint64_t sampled = 0;
        std::unordered_set<uint16_t> quant_colors;
        for (uint32_t y = 0; y < img.height; y += step) {
            const uint8_t* row = img.pixels.data() + static_cast<size_t>(y) * img.width * 4;
            for (uint32_t x = 0; x < img.width; x += step) {
                const uint8_t b = row[x * 4 + 0];
                const uint8_t g = row[x * 4 + 1];
                const uint8_t r = row[x * 4 + 2];
                const double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                sum_l += lum;
                sum_l2 += lum * lum;
                ++sampled;
                if (quant_colors.size() < 512) {
                    const uint16_t q = static_cast<uint16_t>(((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
                    quant_colors.insert(q);
                }
            }
        }
        const double mean_l = sampled ? (sum_l / static_cast<double>(sampled)) : 0.0;
        const double var_l = sampled ? std::max(0.0, (sum_l2 / static_cast<double>(sampled)) - mean_l * mean_l) : 0.0;
        const double std_l = std::sqrt(var_l);
        const bool blank_or_uniform = (std_l < 1.5 && quant_colors.size() <= 3);
        if (blank_or_uniform) {
            ++blank_count;
            flagged = true;
            if (status == "INSPECTED") status = "BLANK_OR_UNIFORM_FRAME";
        }

        // Pixel-accurate diff against baseline when SHA-256 differs
        if (base_p.has_value() && status != "IDENTICAL_TO_BASELINE") {
            BgraImage bimg = load_wic_bgra(factory.p, *base_p);
            if (bimg.width != img.width || bimg.height != img.height) {
                status = "DIMENSION_MISMATCH";
                flagged = true;
                diff_pct = 100.0;
                diff_pixels = static_cast<int64_t>(total_px);
                ++changed_count;
            } else {
                uint32_t min_x = img.width, min_y = img.height, max_x = 0, max_y = 0;
                for (uint32_t y = 0; y < img.height; ++y) {
                    const uint8_t* r1 = img.pixels.data() + static_cast<size_t>(y) * img.width * 4;
                    const uint8_t* r2 = bimg.pixels.data() + static_cast<size_t>(y) * bimg.width * 4;
                    for (uint32_t x = 0; x < img.width; ++x) {
                        const int db_c = std::abs(static_cast<int>(r1[x * 4 + 0]) - static_cast<int>(r2[x * 4 + 0]));
                        const int dg_c = std::abs(static_cast<int>(r1[x * 4 + 1]) - static_cast<int>(r2[x * 4 + 1]));
                        const int dr_c = std::abs(static_cast<int>(r1[x * 4 + 2]) - static_cast<int>(r2[x * 4 + 2]));
                        const int mx = std::max({db_c, dg_c, dr_c});
                        if (mx > max_channel_delta) max_channel_delta = mx;
                        if (mx > channel_tol) {
                            ++diff_pixels;
                            if (x < min_x) min_x = x;
                            if (y < min_y) min_y = y;
                            if (x > max_x) max_x = x;
                            if (y > max_y) max_y = y;
                        }
                    }
                }
                diff_pct = total_px ? (100.0 * static_cast<double>(diff_pixels) / static_cast<double>(total_px)) : 0.0;
                if (diff_pixels == 0) {
                    status = "IDENTICAL_TO_BASELINE";
                    ++identical_count;
                } else {
                    status = "CHANGED_VS_BASELINE";
                    flagged = true;
                    ++changed_count;
                    diff_bbox = {{"x", min_x}, {"y", min_y}, {"w", max_x - min_x + 1}, {"h", max_y - min_y + 1}};
                }
            }
        }

        items.push_back({
            {"index", i},
            {"path", path_text(abs_p)},
            {"filename", path_text(abs_p.filename())},
            {"width", img.width},
            {"height", img.height},
            {"bytes", fbytes},
            {"sha256", cur_sha},
            {"status", status},
            {"flagged_for_full_res_review", flagged},
            {"mean_luminance", std::round(mean_l * 100.0) / 100.0},
            {"luminance_stddev", std::round(std_l * 100.0) / 100.0},
            {"quantized_colors_sampled", quant_colors.size()},
            {"blank_or_uniform", blank_or_uniform},
            {"has_baseline", has_baseline},
            {"baseline_sha256", base_sha},
            {"diff_pixels", diff_pixels},
            {"diff_pct", std::round(diff_pct * 10000.0) / 10000.0},
            {"max_channel_delta", max_channel_delta},
            {"diff_bbox", std::move(diff_bbox)}
        });

        sheet_cells.push_back(AuditedCell{abs_p, path_text(abs_p.filename()), status, flagged});
    }

    Json contact_sheet_info = nullptr;
    if (make_sheet && !sheet_cells.empty()) {
        const fs::path sheet_out = resolve_image_path(p, contact_sheet_out_str, true);
        const uint32_t cols = std::min<uint32_t>(sheet_cols, static_cast<uint32_t>(sheet_cells.size()));
        const uint32_t rows = static_cast<uint32_t>((sheet_cells.size() + cols - 1) / cols);
        BgraImage canvas;
        canvas.width = pad + cols * (thumb_w + pad);
        canvas.height = pad + rows * (thumb_h + pad);
        canvas.pixels.resize(static_cast<size_t>(canvas.width) * canvas.height * 4);
        // Clean Apple Porcelain light background (#F5F5F7 -> BGR 0xF7, 0xF5, 0xF5)
        for (size_t k = 0; k < canvas.pixels.size(); k += 4) {
            canvas.pixels[k + 0] = 0xF7;
            canvas.pixels[k + 1] = 0xF5;
            canvas.pixels[k + 2] = 0xF5;
            canvas.pixels[k + 3] = 0xFF;
        }

        Json cells_meta = Json::array();
        for (size_t idx = 0; idx < sheet_cells.size(); ++idx) {
            const uint32_t c = static_cast<uint32_t>(idx % cols);
            const uint32_t r = static_cast<uint32_t>(idx / cols);
            const uint32_t cx = pad + c * (thumb_w + pad);
            const uint32_t cy = pad + r * (thumb_h + pad);

            BgraImage thumb = load_wic_bgra(factory.p, sheet_cells[idx].abs_path, thumb_w, thumb_h);
            const uint32_t ox = cx + (thumb_w - thumb.width) / 2;
            const uint32_t oy = cy + (thumb_h - thumb.height) / 2;
            for (uint32_t y = 0; y < thumb.height; ++y) {
                const uint8_t* src_row = thumb.pixels.data() + static_cast<size_t>(y) * thumb.width * 4;
                uint8_t* dst_row = canvas.pixels.data() + (static_cast<size_t>(oy + y) * canvas.width + ox) * 4;
                std::copy_n(src_row, static_cast<size_t>(thumb.width) * 4, dst_row);
            }
            if (sheet_cells[idx].flagged) {
                draw_rect_border(canvas, cx, cy, thumb_w, thumb_h, 0x20, 0x2D, 0xD9, 3); // red border on flagged cells
            } else if (sheet_cells[idx].status == "IDENTICAL_TO_BASELINE") {
                draw_rect_border(canvas, cx, cy, thumb_w, thumb_h, 0x5E, 0xA3, 0x22, 2); // green border on identical
            } else {
                draw_rect_border(canvas, cx, cy, thumb_w, thumb_h, 0xDB, 0xD5, 0xD1, 1); // subtle neutral border
            }
            cells_meta.push_back({
                {"index", idx},
                {"filename", sheet_cells[idx].label},
                {"original_path", path_text(sheet_cells[idx].abs_path)},
                {"col", c},
                {"row", r},
                {"x", cx},
                {"y", cy},
                {"w", thumb_w},
                {"h", thumb_h},
                {"status", sheet_cells[idx].status},
                {"flagged", sheet_cells[idx].flagged}
            });
        }
        save_wic_png(factory.p, sheet_out, canvas);
        std::error_code ec;
        const int64_t sheet_bytes = static_cast<int64_t>(fs::file_size(native_path(sheet_out), ec));
        contact_sheet_info = {
            {"path", path_text(sheet_out)},
            {"sha256", hash_file(sheet_out)},
            {"width", canvas.width},
            {"height", canvas.height},
            {"cols", cols},
            {"rows", rows},
            {"bytes", sheet_bytes},
            {"original_total_bytes", total_original_bytes},
            {"compression_ratio_vs_originals", total_original_bytes > 0
                ? std::round(1000.0 * static_cast<double>(sheet_bytes) / static_cast<double>(total_original_bytes)) / 1000.0
                : 1.0},
            {"cells", std::move(cells_meta)}
        };
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    return {
        {"schema", "migratool.visual_audit/1"},
        {"ok", true},
        {"engine", "win32_wic_native"},
        {"originals_untouched", true},
        {"images_count", items.size()},
        {"identical_to_baseline_count", identical_count},
        {"changed_vs_baseline_count", changed_count},
        {"blank_or_uniform_count", blank_count},
        {"full_res_review_needed_count", changed_count + blank_count},
        {"original_total_bytes", total_original_bytes},
        {"elapsed_ms", elapsed_ms},
        {"contact_sheet", std::move(contact_sheet_info)},
        {"items", std::move(items)}
    };
}

} // namespace mt

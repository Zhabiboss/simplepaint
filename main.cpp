#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <optional>
#include <algorithm>
#include <map>
#include <cmath>
#include <memory>
#include <filesystem>
#include <ctime>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <iomanip>
#include "windows.h"

#include <SFML/Graphics.hpp>
#include <nlohmann/json.hpp>
#include "imgui/imgui.h"
#include "imgui/imgui-SFML.h"
#include "miniz.h"
#include "portable-file-dialogs.h"

using json = nlohmann::json;

sf::Color blendOver(sf::Color dst, sf::Color src) { // add color src to destination color dst with transparency
    if (src.a == 255) return src;
    float sa = src.a / 255.f;
    float da = dst.a / 255.f;
    float outA = sa + da * (1 - sa);
    if (outA <= 0) return sf::Color::Transparent;
    auto mix = [&](std::uint8_t s, std::uint8_t d) {
        return static_cast<std::uint8_t>(std::round((s * sa + d * da * (1 - sa)) / outA));
    };
    return sf::Color(mix(src.r, dst.r), mix(src.g, dst.g), mix(src.b, dst.b),
                     static_cast<std::uint8_t>(std::round(outA * 255)));
}

float brushProfile(float d, float radius, float hardness) {
    float fade = std::max(1.f, radius * (1 - hardness));
    return std::clamp((radius + 0.5f - d) / fade, 0.f, 1.f);
}

float dabSpacing(float radius) {
    return std::max(1.f, radius * 0.5f);
}

struct BrushTable {
    float radius = 0, hardness = 0, flow = 0;
    float outer = 0;
    float step = 0;
    int size = 0;
    std::vector<float> table;

    float dabDensity(float d) const {
        float c = flow * brushProfile(d, radius, hardness);
        return -std::log(1 - std::min(c, 0.9999f));
    }

    void build(float radius_, float hardness_, float flow_) {
        radius = radius_; hardness = hardness_; flow = flow_;
        outer = radius + 0.5f;
        step = std::min(0.25f, outer / 32);
        size = static_cast<int>(std::ceil(outer / step)) + 2;
        table.assign(static_cast<size_t>(size) * size, 0.f);
        for (int hi = 0; hi < size; hi++) {
            float h = hi * step;
            float previous = dabDensity(h);
            for (int ti = 1; ti < size; ti++) {
                float t = ti * step;
                float current = dabDensity(std::sqrt(h * h + t * t));
                table[static_cast<size_t>(hi) * size + ti] = table[static_cast<size_t>(hi) * size + ti - 1] + 0.5f * step * (previous + current);
                previous = current;
            }
        }
    }

    float integral(float h, float t) const {
        if (h >= outer) return 0;
        float sign = t < 0 ? -1.f : 1.f;
        float fh = h / step, ft = std::min(std::abs(t), outer) / step;
        int h0 = std::min(static_cast<int>(fh), size - 2), t0 = std::min(static_cast<int>(ft), size - 2);
        float wh = std::min(fh - h0, 1.f), wt = std::min(ft - t0, 1.f);
        const float* row0 = &table[static_cast<size_t>(h0) * size];
        const float* row1 = row0 + size;
        float a = row0[t0] + (row0[t0 + 1] - row0[t0]) * wt;
        float b = row1[t0] + (row1[t0 + 1] - row1[t0]) * wt;
        return sign * (a + (b - a) * wh);
    }
};

const BrushTable& brushTable(float radius, float hardness, float flow) {
    static std::vector<std::unique_ptr<BrushTable>> cache;
    for (const auto& t : cache)
        if (t->radius == radius && t->hardness == hardness && t->flow == flow) return *t;
    if (cache.size() >= 16) cache.erase(cache.begin());
    cache.push_back(std::make_unique<BrushTable>());
    cache.back()->build(radius, hardness, flow);
    return *cache.back();
}

void addDensity(sf::Image& image, const sf::Image& base, int px, int py, float add,
                sf::Color color, bool erase, std::vector<float>& density) {
    int imgWidth = static_cast<int>(image.getSize().x);
    float& total = density[static_cast<size_t>(py) * imgWidth + px];
    float before = total;
    total += add;
    float coverage = 1 - std::exp(-total);
    if (std::round((1 - std::exp(-before)) * 255) == std::round(coverage * 255)) return;

    sf::Vector2u pos(static_cast<unsigned>(px), static_cast<unsigned>(py));
    sf::Color under = base.getPixel(pos);
    if (erase) {
        under.a = static_cast<std::uint8_t>(std::round(under.a * (1 - coverage)));
        image.setPixel(pos, under);
    } else {
        std::uint8_t alpha = static_cast<std::uint8_t>(std::round(coverage * color.a));
        image.setPixel(pos, blendOver(under, sf::Color(color.r, color.g, color.b, alpha)));
    }
}

struct PixelBox { int left, top, right, bottom; };
PixelBox brushBox(const sf::Image& image, sf::Vector2f a, sf::Vector2f b, float outer) {
    int w = static_cast<int>(image.getSize().x), h = static_cast<int>(image.getSize().y);
    return { std::max(0, static_cast<int>(std::floor(std::min(a.x, b.x) - outer))),
             std::max(0, static_cast<int>(std::floor(std::min(a.y, b.y) - outer))),
             std::min(w - 1, static_cast<int>(std::ceil(std::max(a.x, b.x) + outer))),
             std::min(h - 1, static_cast<int>(std::ceil(std::max(a.y, b.y) + outer))) };
}

void drawDab(sf::Image& image, const sf::Image& base, const BrushTable& brush, sf::Vector2f c,
             sf::Color color, bool erase, std::vector<float>& density) {
    PixelBox box = brushBox(image, c, c, brush.outer);
    for (int py = box.top; py <= box.bottom; ++py)
        for (int px = box.left; px <= box.right; ++px) {
            float d = (sf::Vector2f(px + 0.5f, py + 0.5f) - c).length();
            if (d >= brush.outer) continue;
            float add = brush.dabDensity(d);
            if (add > 0) addDensity(image, base, px, py, add, color, erase, density);
        }
}

void drawSegment(sf::Image& image, const sf::Image& base, const BrushTable& brush, float spacing,
                 sf::Vector2f a, sf::Vector2f b, sf::Color color, bool erase, std::vector<float>& density) {
    float length = (b - a).length();
    if (length <= 0) return;
    float maxPiece = std::max(8.f, 4 * brush.outer);
    if (length > maxPiece) {
        int pieces = static_cast<int>(std::ceil(length / maxPiece));
        for (int i = 0; i < pieces; i++)
            drawSegment(image, base, brush, spacing, a + (b - a) * (static_cast<float>(i) / pieces),
                        a + (b - a) * (static_cast<float>(i + 1) / pieces), color, erase, density);
        return;
    }

    int imgWidth = static_cast<int>(image.getSize().x);
    sf::Vector2f dir = (b - a) / length;
    PixelBox box = brushBox(image, a, b, brush.outer);
    for (int py = box.top; py <= box.bottom; ++py)
        for (int px = box.left; px <= box.right; ++px) {
            if (density[static_cast<size_t>(py) * imgWidth + px] > 12) continue;
            sf::Vector2f rel = sf::Vector2f(px + 0.5f, py + 0.5f) - a;
            float along = rel.x * dir.x + rel.y * dir.y;
            float h = std::abs(rel.x * dir.y - rel.y * dir.x);
            if (h >= brush.outer) continue;
            float add = (brush.integral(h, length - along) - brush.integral(h, -along)) / spacing;
            if (add > 0) addDensity(image, base, px, py, add, color, erase, density);
        }
}

struct UndoPatch {
    sf::Vector2u position;
    sf::Image pixels;
};

float colorDifference(sf::Color p, sf::Color q) {
    float pa = p.a / 255.f, qa = q.a / 255.f;
    float dr = p.r * pa - q.r * qa;
    float dg = p.g * pa - q.g * qa;
    float db = p.b * pa - q.b * qa;
    float da = static_cast<float>(p.a) - static_cast<float>(q.a);
    return std::sqrt(dr * dr + dg * dg + db * db + da * da);
}

sf::Vector3u colorToVector(sf::Color color) { return sf::Vector3u(color.r, color.g, color.b); }

sf::Vector3f rgbToHsv(sf::Color rgb) {
    sf::Vector3f c = static_cast<sf::Vector3f>(colorToVector(rgb));
    float r = c.x / 255.f;
    float g = c.y / 255.f;
    float b = c.z / 255.f;
    float cmax = std::max({r, g, b}), cmin = std::min({r, g, b});
    float d = cmax - cmin;

    float v = cmax * 100;
    float s = cmax == 0 ? 0 : 100 * d / cmax;
    float h = 0;
    if (d == 0) h = 0;
    else if (cmax == r) h = 60 * std::fmod((g - b) / d, 6.f);
    else if (cmax == g) h = 60 * ((b - r) / d + 2.f);
    else if (cmax == b) h = 60 * ((r - g) / d + 4.f);

    return sf::Vector3f(h, s, v);
}

sf::Vector3f hsvDifference(sf::Color p, sf::Color q) {
    sf::Vector3f d = rgbToHsv(p) - rgbToHsv(q);
    return sf::Vector3f(std::abs(d.x), std::abs(d.y), std::abs(d.z));
}

bool vectorGreaterThan(sf::Vector3f p, sf::Vector3f q) { return p.x > q.x && p.y > q.y && p.z > q.z; }
bool vectorLesserThan(sf::Vector3f p, sf::Vector3f q) { return p.x < q.x && p.y < q.y && p.z < q.z; }

bool floodFill(sf::Image& image, sf::Vector2u start, sf::Color color,
               sf::Vector2u& minCorner, sf::Vector2u& maxCorner, float maxDifference = 150) {
    sf::Vector2u size = image.getSize();
    if (start.x >= size.x || start.y >= size.y) return false;
    sf::Color old = image.getPixel(start);
    if (old == color) return false;

    std::vector<std::uint8_t> visited(static_cast<size_t>(size.x) * size.y, 0);
    bool changed = false;
    minCorner = start;
    maxCorner = start;
    std::vector<sf::Vector2u> pixels = {start};
    while (!pixels.empty()) {
        sf::Vector2u pixel = pixels.back();
        pixels.pop_back();
        if (pixel.x >= size.x || pixel.y >= size.y) continue;
        std::uint8_t& seen = visited[static_cast<size_t>(pixel.y) * size.x + pixel.x];
        if (seen) continue;
        seen = 1;
        sf::Color pixelColor = image.getPixel(pixel);
        if (colorDifference(pixelColor, old) > maxDifference) continue;
        if (pixelColor != color) {
            sf::Color newColor = color;
            image.setPixel(pixel, newColor);
            minCorner = {std::min(minCorner.x, pixel.x), std::min(minCorner.y, pixel.y)};
            maxCorner = {std::max(maxCorner.x, pixel.x), std::max(maxCorner.y, pixel.y)};
            changed = true;
        }
        pixels.push_back(pixel - sf::Vector2u(1, 0));
        pixels.push_back(pixel + sf::Vector2u(1, 0));
        pixels.push_back(pixel - sf::Vector2u(0, 1));
        pixels.push_back(pixel + sf::Vector2u(0, 1));
    }
    return changed;
}

class Stroke {
public:
    std::vector<sf::Vector2f> points = {};
    bool isEraser;
    sf::Color color;
    std::vector<float> thickness = {};
    float baseThickness;
    int layer;
    int id;
    float hardness = 1.f;
    float flow = 1.f;
    bool isFill = false;
    UndoPatch filled;

    Stroke(bool isEraser_, sf::Color color_, float baseThickness_, int id_, int layer_ = 0) {
        isEraser = isEraser_;
        color = color_;
        baseThickness = baseThickness_;
        layer = layer_;
        id = id_;
    }

    void addPoint(sf::Vector2f position, float pressure = 1) {
        points.push_back(position);
        thickness.push_back(baseThickness * pressure);
    }

    void renderPiece(sf::Image& image, const sf::Image& base, size_t i, std::vector<float>& density) const {
        if (i == 0) {
            // removed because it was adding an extra one at the beginning which fucked with transparent brushes in a way i don't like
            //drawDab(image, base, brushTable(thickness[0], hardness, flow), points[0], color, isEraser, density);
            return;
        }
        float radius = 0.5f * (thickness[i - 1] + thickness[i]);
        drawSegment(image, base, brushTable(radius, hardness, flow), dabSpacing(radius),
                    points[i - 1], points[i], color, isEraser, density);
    }

    void render(sf::Image& image, std::vector<float>& density) const {
        if (isFill) {
            if (!image.copy(filled.pixels, filled.position))
                std::cerr << "Failed to redraw bucket fill." << std::endl;
            return;
        }
        std::fill(density.begin(), density.end(), 0.f);
        const sf::Image base = image;
        for (size_t i = 0; i < points.size(); i++) renderPiece(image, base, i, density);
    }
};

struct State {
    size_t strokeCount;
    sf::Color bgColor;
    std::vector<int> layerOrder;
};

struct Layer {
    sf::Image baked;
    sf::Image live;
    sf::Texture texture;
    bool hidden = false;
    float opacity = 1.f;
    int blendIndex = 0;
};

struct LayerBlendMode {
    const char* name;
    sf::BlendMode mode;
    float neutral;
    bool overCopy = false;
};

sf::BlendMode layerBlend(sf::BlendMode::Factor src, sf::BlendMode::Factor dst, sf::BlendMode::Equation equation) {
    return sf::BlendMode(src, dst, equation,
                         sf::BlendMode::Factor::One, sf::BlendMode::Factor::OneMinusSrcAlpha, sf::BlendMode::Equation::Add);
}

const LayerBlendMode layerBlendModes[] = {
    {"Normal",   layerBlend(sf::BlendMode::Factor::One, sf::BlendMode::Factor::OneMinusSrcAlpha, sf::BlendMode::Equation::Add), 0.f},
    {"Add",      layerBlend(sf::BlendMode::Factor::One, sf::BlendMode::Factor::One, sf::BlendMode::Equation::Add), 0.f},
    {"Subtract", layerBlend(sf::BlendMode::Factor::One, sf::BlendMode::Factor::One, sf::BlendMode::Equation::ReverseSubtract), 0.f},
    {"Multiply", layerBlend(sf::BlendMode::Factor::DstColor, sf::BlendMode::Factor::Zero, sf::BlendMode::Equation::Add), 1.f},
    {"Screen",   layerBlend(sf::BlendMode::Factor::OneMinusDstColor, sf::BlendMode::Factor::One, sf::BlendMode::Equation::Add), 0.f},
    {"Darken",   sf::BlendMode(sf::BlendMode::Factor::One, sf::BlendMode::Factor::One, sf::BlendMode::Equation::Min,
                               sf::BlendMode::Factor::One, sf::BlendMode::Factor::One, sf::BlendMode::Equation::Max), 0.f, true},
    {"Lighten",  sf::BlendMode(sf::BlendMode::Factor::One, sf::BlendMode::Factor::One, sf::BlendMode::Equation::Max,
                               sf::BlendMode::Factor::One, sf::BlendMode::Factor::One, sf::BlendMode::Equation::Max), 0.f, true},
};
constexpr int layerBlendModeCount = sizeof(layerBlendModes) / sizeof(layerBlendModes[0]);

const char* layerShaderSource = R"(
uniform sampler2D layerTexture;
uniform float neutral;
void main() {
    vec4 c = texture2D(layerTexture, gl_TexCoord[0].xy) * gl_Color;
    gl_FragColor = vec4(mix(vec3(neutral), c.rgb, c.a), c.a);
}
)";

int zipFolder(const std::filesystem::path& source, const std::filesystem::path& destination) {
    if (!std::filesystem::exists(source) || !std::filesystem::is_directory(source)) {
        std::cerr << "Filesystem error: source directory does not exist." << std::endl;
        return 1;
    }

    mz_zip_archive zipArchive;
    std::memset(&zipArchive, 0, sizeof(zipArchive));
    if (!mz_zip_writer_init_file(&zipArchive, destination.string().c_str(), 0)) {
        std::cerr << "Filesystem error: failed to initialize zip file." << std::endl;
        return 2;
    }

    for (const auto& entry : std::filesystem::recursive_directory_iterator(source)) {
        if (entry.is_regular_file()) {
            std::filesystem::path relativePath = std::filesystem::relative(entry.path(), source);

            std::string archiveEntryName = relativePath.generic_string();
            std::string fullSourcePath = entry.path().string();

            if (!mz_zip_writer_add_file(&zipArchive, archiveEntryName.c_str(), fullSourcePath.c_str(), nullptr, 0, MZ_DEFAULT_COMPRESSION)) {
                std::cerr << "Filesystem error: failed to add file: " << fullSourcePath << std::endl;
                mz_zip_writer_end(&zipArchive);
                return 3;
            }
        }
    }
    if (!mz_zip_writer_finalize_archive(&zipArchive)) {
        std::cerr << "Filesystem error: failed to finalize zip archive." << std::endl;
        mz_zip_writer_end(&zipArchive);
        return 4;
    }

    mz_zip_writer_end(&zipArchive);
    return 0;
}

int unzipFile(const std::string& source, const std::string& destination) {
    mz_zip_archive zip;
    std::memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, source.c_str(), 0)) {
        std::cerr << "Filesystem error: failed to open zip: " << source << std::endl;
        return 1;
    }

    std::filesystem::create_directories(destination);
    mz_uint numFiles = mz_zip_reader_get_num_files(&zip);

    for (mz_uint i = 0; i < numFiles; ++i) {
        mz_zip_archive_file_stat fileStat;
        if (!mz_zip_reader_file_stat(&zip, i, &fileStat)) continue;

        std::filesystem::path destinationPath = std::filesystem::path(destination) / fileStat.m_filename;

        if (mz_zip_reader_is_file_a_directory(&zip, i)) {
            std::filesystem::create_directories(destinationPath);
        } else {
            std::filesystem::create_directories(destinationPath.parent_path());
            if (!mz_zip_reader_extract_to_file(&zip, i, destinationPath.string().c_str(), 0)) {
                std::cerr << "Filesystem error: failed to extract: " << fileStat.m_filename << std::endl; // if fails, probably don't wanna abort prematurely
            }
        }
    }

    mz_zip_reader_end(&zip);
    return 0;
}

/*
HBITMAP getClipboardBitmap() {
    if (!OpenClipboard(nullptr)) return nullptr;
    HBITMAP hCopy = nullptr;
    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        HBITMAP hClipBitmap = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        if (hClipBitmap != nullptr) {
            hCopy = static_cast<HBITMAP>(CopyImage(hClipBitmap, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
        }
    }
    CloseClipboard();
    return hCopy;
}

sf::Image bitmapToImage(HBITMAP hBitmap) {
    sf::Image sfImage;
    if (!hBitmap) return sfImage;

    BITMAP bm;
    if (!GetObject(hBitmap, sizeof(BITMAP), &bm)) return sfImage;

    int width = bm.bmWidth;
    int height = bm.bmHeight;

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    std::vector<std::uint8_t> pixels(width * height * 4);
    HDC hdc = GetDC(nullptr);
    int lines = GetDIBits(hdc, hBitmap, 0, height, pixels.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);

    if (lines == 0) return sfImage;

    for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
    //sfImage.create(width, height, pixels.data());
    return sfImage;
}
*/

void dottedLine(sf::Vector2i p1, sf::Vector2i p2, sf::RenderWindow* window,
                float dotLength = 10, float gapLength = 10, float thickness = 1,
                sf::Color dotColor = sf::Color(255, 255, 255), sf::Color gapColor = sf::Color(100, 100, 100)) {

    float length = static_cast<sf::Vector2f>(p2 - p1).length();
    if (length <= 0.f || dotLength <= 0.f || gapLength <= 0.f) return;
    sf::Vector2f dir = static_cast<sf::Vector2f>(p2 - p1) / length;
    sf::Vector2f constructed(p1);

    bool isDot = true;
    bool done = false;

    sf::Vector2f normal = dir.perpendicular() * (thickness / 2.f);
    std::vector<sf::Vertex> vertices;

    while (!done) {
        float currentLength = isDot ? dotLength : gapLength;
        if (currentLength + (constructed - static_cast<sf::Vector2f>(p1)).length() >= length) {
            currentLength = length - (constructed - static_cast<sf::Vector2f>(p1)).length();
            done = true;
        }
        sf::Color currentColor = isDot ? dotColor : gapColor;
        isDot = !isDot;
        sf::Vector2f a = constructed;
        sf::Vector2f b = constructed + dir * currentLength;
        vertices.push_back({a + normal, currentColor});
        vertices.push_back({b + normal, currentColor});
        vertices.push_back({b - normal, currentColor});
        vertices.push_back({a + normal, currentColor});
        vertices.push_back({b - normal, currentColor});
        vertices.push_back({a - normal, currentColor});
        constructed = b;
    }
    window->draw(vertices.data(), vertices.size(), sf::PrimitiveType::Triangles);
}

class RectSelection {
public:
    sf::Image pixels;
    sf::Texture texture;
    sf::Vector2f position;
    sf::Vector2f size_;
    float angle;
    sf::Vector2f scale{1.f, 1.f};

    RectSelection(sf::Vector2f pos) {
        position = pos;
    }

    void updateTexture() {
        if (!texture.loadFromImage(pixels))
            std::cerr << "Failed to load selection texture\n";
        texture.setSmooth(true);
    }

    sf::Transform getTransform() const {
        sf::Vector2f half = sf::Vector2f(size_) / 2.f;
        sf::Transform t;
        t.translate(sf::Vector2f(position) + half);
        t.rotate(sf::radians(angle));
        t.scale(scale);
        t.translate(-half);
        return t;
    }

    void preview(sf::RenderWindow* window, const sf::Transform& canvasTransform) const {
        sf::Transform t = canvasTransform * getTransform();

        sf::Sprite sprite(texture);
        window->draw(sprite, t);

        sf::Vector2f s(size_);
        sf::Vector2f corners[4] = {
            t.transformPoint({0.f, 0.f}), t.transformPoint({s.x, 0.f}),
            t.transformPoint(s), t.transformPoint({0.f, s.y})
        };
        for (int i = 0; i < 4; i++) dottedLine(static_cast<sf::Vector2i>(corners[i]), static_cast<sf::Vector2i>(corners[(i + 1) % 4]), window);
    }
};

class Canvas {
public:
    int width, height;
    int x, y;
    sf::Color bgColor;
    std::map<int, Layer> layers;
    std::vector<int> layerOrder;
    //std::vector<bool> hidden;
    //std::vector<float> layerOpacities;
    std::vector<Stroke> strokes;
    std::vector<UndoPatch> patches;
    sf::Image strokeStartImage;
    float smoothing = 0.5f; // property of canvas and not stroke because it's a parameter of the mouse handler and not the brush itself
    sf::Vector2f lastMouse;
    sf::Vector2f smoothedMouse;
    int strokeCount = 0;
    std::vector<Stroke> sortedStrokes;
    bool isPainting = false;
    int selectedLayer = 0;
    int selectedThickness = 2;
    sf::Color selectedColor = sf::Color::Black;
    Stroke currentStroke = Stroke(false, selectedColor, selectedThickness, 0, selectedLayer);
    bool isSorted = false;
    bool isBucketFillSelected = false;
    bool filling = false;
    float bucketFillMaxColorDifference = 150;
    std::vector<float> strokeMask;

    float angle = 0;
    float scale = 1;

    std::vector<State> saveStates;
    size_t currentState = 0;
    static constexpr size_t maxUndo = 50;

    sf::RenderTexture composite;
    sf::RenderTexture blendScratch;
    sf::Shader layerShader;
    bool layerShaderReady = false;

    Canvas(int width_, int height_, sf::Color bgColor_, int x_ = 0, int y_ = 0) {
        width = width_;
        height = height_;
        bgColor = bgColor_;
        x = x_;
        y = y_;
        strokeMask.assign(static_cast<size_t>(width) * height, 0.f);
        getLayer(0);
        saveStates.push_back({0, bgColor, layerOrder});
        if (!composite.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}))
            std::cerr << "Failed to create the canvas render texture." << std::endl;
        if (!sf::Shader::isAvailable()) std::cerr << "Shaders are not supported, layer blend modes are disabled." << std::endl;
        else if (!layerShader.loadFromMemory(layerShaderSource, sf::Shader::Type::Fragment))
            std::cerr << "Failed to compile the layer shader, layer blend modes are disabled." << std::endl;
        else {
            layerShader.setUniform("layerTexture", sf::Shader::CurrentTexture);
            layerShaderReady = true;
        }
    }

    void drawLayer(Layer& layer) {
        layer.texture.update(layer.live);
        sf::Sprite sprite(layer.texture);
        sprite.setColor({255, 255, 255, static_cast<std::uint8_t>(std::round(255 * std::clamp(layer.opacity, 0.f, 1.f)))});
        if (!layerShaderReady) {
            composite.draw(sprite);
            return;
        }
        const LayerBlendMode& blend = layerBlendModes[std::clamp(layer.blendIndex, 0, layerBlendModeCount - 1)];
        layerShader.setUniform("neutral", blend.neutral);
        if (!blend.overCopy) {
            sf::RenderStates states(blend.mode);
            states.shader = &layerShader;
            composite.draw(sprite, states);
            return;
        }

        if (blendScratch.getSize() != composite.getSize() && !blendScratch.resize(composite.getSize())) {
            std::cerr << "Failed to create the blend texture." << std::endl;
            return;
        }
        composite.display();
        blendScratch.clear(sf::Color::Transparent);
        blendScratch.draw(sf::Sprite(composite.getTexture()), sf::BlendNone);
        sf::RenderStates over(layerBlendModes[0].mode);
        over.shader = &layerShader;
        blendScratch.draw(sprite, over);
        blendScratch.display();
        composite.draw(sf::Sprite(blendScratch.getTexture()), blend.mode);
    }

    Layer& getLayer(int layer) {
        auto it = layers.find(layer);
        if (it == layers.end()) {
            it = layers.emplace(layer, Layer{}).first;
            it->second.baked.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}, sf::Color::Transparent);
            it->second.live.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}, sf::Color::Transparent);
            if (!it->second.texture.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}))
                std::cerr << "Failed to create layer texture." << std::endl;
            layerOrder.push_back(layer);
            //layerOpacities.push_back(1);
            //hidden.push_back(false);
        }
        return it->second;
    }

    sf::Transform getTransform() const {
        sf::Transform t;
        t.translate({x + width / 2.f, y + height / 2.f});
        t.rotate(sf::radians(angle));
        t.scale({scale, scale});
        t.translate({-width / 2.f, -height / 2.f});
        return t;
    }

    bool handleMouse(sf::RenderWindow* window) {
        sf::Vector2f mouse = window->mapPixelToCoords(sf::Mouse::getPosition(*window));
        sf::Vector2f local = getTransform().getInverse().transformPoint(mouse);
        bool inside = local.x >= 0 && local.y >= 0 && local.x < width && local.y < height;

        if (!sf::Mouse::isButtonPressed(sf::Mouse::Button::Left)) filling = false;
        if (sf::Mouse::isButtonPressed(sf::Mouse::Button::Left) && inside) {
            if (isBucketFillSelected) {
                if (!filling) {
                    filling = true;
                    return bucketFill_(static_cast<sf::Vector2u>(local));
                } else return false;
            }
            else if (!isPainting) beginStroke(local);
            else continueStroke(local);
            return true;
        } else if (isPainting) {
            endStroke();
            return true;
        }
        return false;
    }

    bool bucketFill_(sf::Vector2u position) {
        Layer& target = getLayer(selectedLayer);
        sf::Image before = target.live;
        sf::Vector2u minCorner, maxCorner;
        if (!floodFill(target.live, position, currentStroke.color, minCorner, maxCorner, bucketFillMaxColorDifference)) return false;

        sf::Vector2u size(maxCorner.x - minCorner.x + 1, maxCorner.y - minCorner.y + 1);
        sf::IntRect area{sf::Vector2i(minCorner), sf::Vector2i(size)};

        UndoPatch undo;
        undo.position = minCorner;
        undo.pixels.resize(size);
        if (!undo.pixels.copy(before, {0, 0}, area))
            std::cerr << "Failed to save undo pixels." << std::endl;

        Stroke fill(false, currentStroke.color, 0, ++strokeCount, selectedLayer);
        fill.isFill = true;
        fill.filled.position = minCorner;
        fill.filled.pixels.resize(size);
        if (!fill.filled.pixels.copy(target.live, {0, 0}, area))
            std::cerr << "Failed to save bucket fill." << std::endl;

        addStroke(fill, std::move(undo));
        return true;
    }

    void beginStroke(sf::Vector2f position) {
        strokeCount++;
        currentStroke.id = strokeCount;
        std::fill(strokeMask.begin(), strokeMask.end(), 0.f);
        strokeStartImage = getLayer(currentStroke.layer).live;
        isPainting = true;
        lastMouse = position;
        smoothedMouse = position;
        paintTo(position);
    }

    void continueStroke(sf::Vector2f position) {
        if (position == lastMouse) return;
        lastMouse = position;
        smoothedMouse += (position - smoothedMouse) * (1 - smoothing);
        paintTo(smoothedMouse);
    }

    void paintTo(sf::Vector2f position) {
        currentStroke.addPoint(position);
        currentStroke.renderPiece(getLayer(currentStroke.layer).live, strokeStartImage,
                                  currentStroke.points.size() - 1, strokeMask);
    }

    void endStroke() {
        if (smoothedMouse != lastMouse) paintTo(lastMouse);
        isPainting = false;
        addStroke(currentStroke, makePatch(currentStroke, strokeStartImage));
        currentStroke.points.clear();
        currentStroke.points.shrink_to_fit();
        currentStroke.thickness.clear();
        currentStroke.thickness.shrink_to_fit();
    }

    UndoPatch makePatch(const Stroke& stroke, const sf::Image& before) const { // finds the bounds for the newest addition and saves it
        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
        for (size_t i = 0; i < stroke.points.size(); i++) {
            float cx = stroke.points[i].x, cy = stroke.points[i].y, r = stroke.thickness[i];
            minX = std::min(minX, cx - r - 1); maxX = std::max(maxX, cx + r + 1);
            minY = std::min(minY, cy - r - 1); maxY = std::max(maxY, cy + r + 1);
        }
        int left = std::max(0, static_cast<int>(std::floor(minX)));
        int top = std::max(0, static_cast<int>(std::floor(minY)));
        int right = std::min(width - 1, static_cast<int>(std::ceil(maxX)));
        int bottom = std::min(height - 1, static_cast<int>(std::ceil(maxY)));

        UndoPatch patch;
        patch.position = {static_cast<unsigned>(left), static_cast<unsigned>(top)};
        sf::Vector2u size(static_cast<unsigned>(right - left + 1), static_cast<unsigned>(bottom - top + 1));
        patch.pixels.resize(size);
        if (!patch.pixels.copy(before, {0, 0}, sf::IntRect({left, top}, {static_cast<int>(size.x), static_cast<int>(size.y)})))
            std::cerr << "Failed to save undo pixels." << std::endl;
        return patch;
    }

    int addLayer() {
        discardRedo();
        int id = layers.rbegin()->first + 1;
        getLayer(id);
        pushState();
        return id;
    }

    void moveLayer(int index, int dir) {
        int other = index + dir;
        if (other < 0 || other >= static_cast<int>(layerOrder.size())) return;
        discardRedo();
        std::swap(layerOrder[index], layerOrder[other]);
        pushState();
    }

    void ensureValidSelection() {
        if (std::find(layerOrder.begin(), layerOrder.end(), selectedLayer) == layerOrder.end())
            changeLayer(layerOrder.back());
    }

    void changeLayer(int layer) {
        selectedLayer = layer;
        currentStroke.layer = layer;
    }

    void changeThickness(int thickness) {
        selectedThickness = thickness;
        currentStroke.baseThickness = thickness;
    }

    void changeColor(sf::Color color) {
        selectedColor = color;
        currentStroke.color = color;
    }

    void discardRedo() {
        saveStates.erase(saveStates.begin() + currentState + 1, saveStates.end());
        strokes.erase(strokes.begin() + saveStates[currentState].strokeCount, strokes.end());
        patches.resize(strokes.size());
        removeUnusedLayers();
    }

    void removeUnusedLayers() {
        for (auto it = layers.begin(); it != layers.end(); ) {
            int id = it->first;
            bool used = std::any_of(saveStates.begin(), saveStates.end(), [&](const State& s) {
                return std::find(s.layerOrder.begin(), s.layerOrder.end(), id) != s.layerOrder.end();
            });
            if (used) ++it;
            else it = layers.erase(it);
        }
    }

    void pushState() {
        saveStates.push_back({strokes.size(), bgColor, layerOrder});
        currentState = saveStates.size() - 1;
        bakeOldStates();
    }

    void bakeOldStates() {
        while (saveStates.size() > maxUndo + 1 && currentState > 0) {
            size_t added = saveStates[1].strokeCount - saveStates[0].strokeCount;
            if (added == 1) {
                strokes[0].render(getLayer(strokes[0].layer).baked, strokeMask);
                strokes.erase(strokes.begin());
                patches.erase(patches.begin());
                isSorted = false;
            }
            saveStates.erase(saveStates.begin());
            for (State& s : saveStates) s.strokeCount -= added;
            currentState--;
        }
        removeUnusedLayers();
    }

    void addStroke(const Stroke& stroke, UndoPatch patch) {
        discardRedo();
        strokes.push_back(stroke);
        patches.push_back(std::move(patch));
        isSorted = false;
        pushState();
    }

    void previewBgColor(sf::Color color) {
        bgColor = color;
    }

    void commitBgColor() {
        if (bgColor == saveStates[currentState].bgColor) return;
        discardRedo();
        pushState();
    }

    void loadState(size_t index) {
        while (currentState > index) stepBack();
        while (currentState < index) stepForward();
        bgColor = saveStates[currentState].bgColor;
        layerOrder = saveStates[currentState].layerOrder;
        ensureValidSelection();
        isSorted = false;
    }

    void stepBack() {
        size_t before = saveStates[currentState - 1].strokeCount;
        if (saveStates[currentState].strokeCount > before) {
            const UndoPatch& patch = patches[before];
            if (!getLayer(strokes[before].layer).live.copy(patch.pixels, patch.position))
                std::cerr << "Failed to restore undo pixels." << std::endl;
        }
        currentState--;
    }

    void stepForward() {
        size_t before = saveStates[currentState].strokeCount;
        if (saveStates[currentState + 1].strokeCount > before) {
            const Stroke& stroke = strokes[before];
            stroke.render(getLayer(stroke.layer).live, strokeMask);
        }
        currentState++;
    }

    void undo() { if (!isPainting && currentState > 0) loadState(currentState - 1); }
    void redo() { if (!isPainting && currentState + 1 < saveStates.size()) loadState(currentState + 1); }

    void sort_() {
        sortedStrokes.assign(strokes.begin(), strokes.begin() + saveStates[currentState].strokeCount);
        std::sort(sortedStrokes.begin(), sortedStrokes.end(),
            [](const Stroke& a, const Stroke& b) {
                if (a.layer != b.layer) return a.layer < b.layer;
                return a.id < b.id;
            });
        isSorted = true;
    }

    void deleteLayer(int id) {
        if (layerOrder.size() <= 1) return;
        auto it = std::find(layerOrder.begin(), layerOrder.end(), id);
        if (it == layerOrder.end()) return;
        discardRedo();
        size_t index = it - layerOrder.begin();
        layerOrder.erase(it);
        if (selectedLayer == id)
            changeLayer(layerOrder[std::min(index, layerOrder.size() - 1)]);
        pushState();
    }

    void render() {
        if (!isSorted) sort_();
        for (auto& [id, layer] : layers) {
            layer.live = layer.baked;
        }
        for (const Stroke& stroke : sortedStrokes) {
            stroke.render(getLayer(stroke.layer).live, strokeMask);
        }
        if (isPainting) {
            currentStroke.render(getLayer(currentStroke.layer).live, strokeMask);
        }
    }

    int draw(sf::RenderWindow* window) {
        composite.clear(sf::Color::Transparent);
        composite.setSmooth(scale < 1.f);

        sf::RectangleShape background({static_cast<float>(width), static_cast<float>(height)});
        background.setFillColor(bgColor);
        composite.draw(background);

        for (int id : layerOrder) {
            Layer& layer = layers.at(id);
            if (!layer.hidden) drawLayer(layer);
        }
        composite.display();

        sf::RenderStates states(getTransform());
        sf::Sprite canvasSprite(composite.getTexture());
        window->draw(canvasSprite, states);
        return 0;
    }

    int saveResultToFile(std::string destination, std::string name) { // save flattened canvas
        composite.clear(sf::Color::Transparent);

        sf::RectangleShape background({static_cast<float>(width), static_cast<float>(height)});
        background.setFillColor(bgColor);
        composite.draw(background);

        for (int id : layerOrder) {
            Layer& layer = layers.at(id);
            if (!layer.hidden) drawLayer(layer);
        }
        composite.display();
        sf::Image result = composite.getTexture().copyToImage();
        if (!result.saveToFile(destination + "/" + name)) {
            std::cout << "Save error: failed to save canvas to file." << std::endl;
            return 1;
        }
        return 0;
    }

    int saveLayersToFile(std::string destination, std::string name) {
        if (std::filesystem::exists(destination + "/" + name)) std::filesystem::remove(destination + "/" + name);
        std::filesystem::create_directory(destination + "/" + name);
        std::ofstream info(destination + "/" + name + "/info");
        // bg color is not displayed on layers, so it's saved seperately
        info << std::to_string(bgColor.r) << " " << std::to_string(bgColor.g) << " " << std::to_string(bgColor.b) << " " << std::to_string(bgColor.a) << std::endl;
        info << std::to_string(width) << " " << std::to_string(height) << std::endl;
        for (int id : layerOrder) {
            Layer& layer = layers.at(id);
            sf::Image image = layer.live;
            if (!image.saveToFile(destination + "/" + name + "/" + std::to_string(id) + ".png")) {
                std::cout << "Save error: failed to save layer with id " << std::to_string(id) << "." << std::endl;
                return 1;
            }
            std::string hidden = layer.hidden ? "1" : "0";
            info << std::to_string(id) << " " << std::to_string(layer.opacity) << " " << hidden << " " << std::to_string(layer.blendIndex) << std::endl;
        }
        info.close();

        if (int e = zipFolder(destination + "/" + name, destination + "/" + name + ".spt"); e != 0) return e; // not gonna handle that here
        try { std::filesystem::remove_all(destination + "/" + name); }
        catch (const std::filesystem::filesystem_error& e) {
            std::cerr << "Filesystem error: " << e.what() << std::endl;
            return 1;
        }

        return 0;
    }

    int loadLayersFromFile(std::string source, std::string name) {
        if (!std::filesystem::is_regular_file(std::filesystem::path(source) / name)) {
            std::cout << "Load error: " << source + "/" + name << " is not a valid simplepaint canvas file." << std::endl;
            return 1;
        }
        if (int e = unzipFile(source + "/" + name, source + "/" + name + "_loaded"); e != 0) return e;
        std::ifstream info(source + "/" + name + "_loaded/info");

        std::string line;
        std::getline(info, line);
        std::istringstream stringStream(line);
        std::string word;
        std::vector<int> rgba;
        while (std::getline(stringStream, word, ' ')) rgba.push_back(std::stoi(word));
        if (rgba.size() < 4) {
            std::cout << "Load error: invalid rgba defined in info file of source " << name << std::endl;
            return 2;
        }
        bgColor.r = rgba[0];
        bgColor.g = rgba[1];
        bgColor.b = rgba[2];
        bgColor.a = rgba[3];
        std::getline(info, line);
        std::istringstream stringStream_(line);
        std::string word_;
        std::vector<int> size_;
        while (std::getline(stringStream_, word_, ' ')) size_.push_back(std::stoi(word_));
        if (size_.size() < 2) {
            std::cout << "Load error: invalid size defined in info file of source " << name << std::endl;
            return 3;
        }
        width = size_[0];
        height = size_[1];
        std::vector<std::vector<float>> data;
        while (line != "") {
            std::getline(info, line);
            std::istringstream stringStream__(line);
            std::string word__;
            std::vector<float> data_;
            while (std::getline(stringStream__, word__, ' ')) data_.push_back(std::stof(word__));
            if (data_.size() < 4 && data_.size() != 0) {
                std::cout << "Load error: invalid layer data defined in info file of source " << name << std::endl;
                return 4;
            }
            if (data_.size() != 0) data.push_back(data_);
        }
        info.close();

        layers.clear();
        layerOrder.clear();
        strokes.clear();
        sortedStrokes.clear();
        patches.clear();
        isPainting = false;
        selectedLayer = 0;
        isSorted = false;
        angle = 0;
        scale = 1;
        saveStates.clear();
        currentState = 0;

        composite.clear();
        strokeMask.assign(static_cast<size_t>(width) * height, 0.f);

        std::map<int, std::string> layerImages;
        for (const auto& entry : std::filesystem::directory_iterator(source + "/" + name + "_loaded")) {
            if (entry.path().extension() == ".png") {
                layerImages.emplace(std::stoi(entry.path().stem()), entry.path().string());
            }
        }

        for (const auto layerImage : layerImages) {
            getLayer(layerImage.first);
            sf::Image image;
            image.loadFromFile(layerImage.second);
            layers[layerImage.first].baked = image;
            layers[layerImage.first].live = image;
            layers[layerImage.first].opacity = data[layerImage.first][1];
            layers[layerImage.first].hidden = data[layerImage.first][2] == 1.0 ? true : false;
            layers[layerImage.first].blendIndex = static_cast<int>(data[layerImage.first][3]);
        }
        try { std::filesystem::remove_all(source + "/" + name + "_loaded"); }
        catch (const std::filesystem::filesystem_error& e) {
            std::cout << "Filesystem error: " << e.what() << std::endl; // not returning, probably not a fatal error, right?
        }

        saveStates.push_back({0, bgColor, layerOrder});
        if (!composite.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}))
            std::cerr << "Failed to create the canvas render texture." << std::endl; // oh that's pretty fatal, maybe do quit this time
        return 0;
    }
};

void rewriteCache(std::string projectPath) {
    std::ofstream fsCacheWrite("Resources/cache.json");
    if (!fsCacheWrite.is_open()) { // oh god what the hell happened (doesn't care)
        std::cout << "Filesystem warning: cannot write to cache file. Check for permissions." << std::endl;
    } else {
        json cache = {
            {"projectPath", projectPath}
        };
        fsCacheWrite << std::setw(4) << cache << std::endl;
    }
}

int main() {
    // load settings from file
    std::ifstream fsSettings("Resources/settings.json");
    if (!fsSettings.is_open()) {
        std::cout << "Failed to open settings file." << std::endl;
        return 1;
    }
    std::string version;
    try {
        json data = json::parse(fsSettings);
        version = data["version"];
    }
    catch (const json::exception& e) {
        std::cerr << "Settings error: " << e.what() << std::endl;
    }
    fsSettings.close();

    unsigned windowWidth = 1600;
    unsigned windowHeight = 900;
    int canvasWidth = 1080;
    int canvasHeight = 720;
    float canvasX = windowWidth * 0.325 / 2;
    float canvasY = windowHeight * 0.2 / 2;
    int topBarHeight = 30;
    Canvas canvas(canvasWidth, canvasHeight, sf::Color::White, canvasX, canvasY);
    canvas.render();

    std::string projectPath = "none";
    std::ifstream fsCache("Resources/cache.json");
    if (!fsCache.is_open()) {
        rewriteCache("none");
    } else {
        json cache = json::parse(fsCache);
        projectPath = cache["projectPath"];
    }
    if (projectPath != "none") {
        std::filesystem::path path(projectPath);
        canvas.loadLayersFromFile(path.parent_path().string(), path.filename().string());
    }

    bool fileTab = false;
    std::string promptedProjectPath;
    bool isUserSureNotification = false;
    int confirmationNotificationWidth = 300;
    int confirmationNotificationHeight = 80;
    bool isSaved = false;
    std::string currentProjectPath = "";
    if (projectPath != "none") currentProjectPath = projectPath;

    bool openProjectButtonPressed = false;
    bool saveProjectAsButtonPressed = false;
    bool saveProjectButtonPressed = false;
    bool saveImageAsButtonPressed = false;

    sf::Color appBgColor = sf::Color(12, 4, 15);
    sf::BlendMode invertBlend(sf::BlendMode::Factor::OneMinusDstColor, sf::BlendMode::Factor::OneMinusSrcColor, sf::BlendMode::Equation::Add);

    bool blendModeWindowOpened = false;
    int blendModeWindowPosY = 0;
    bool isBlendSelected = false;
    int selectedBlendLayerId = 0;

    const auto lockedFlag = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;

    sf::RenderWindow window(sf::VideoMode({windowWidth, windowHeight}), "simplepaint v" + version);
    if (!ImGui::SFML::Init(window)) {
        std::cerr << "Failed to initialize ImGui." << std::endl;
        return 3;
    }

    sf::Vector2f mouse0 = window.mapPixelToCoords(sf::Mouse::getPosition(window));

    sf::Clock deltaClock;
    while (window.isOpen()) {
        while (const std::optional event = window.pollEvent()) {
            ImGui::SFML::ProcessEvent(window, *event);
            if (event->is<sf::Event::Closed>())
                window.close();
            else if (const auto* resized = event->getIf<sf::Event::Resized>()) {
                sf::FloatRect visibleArea({0.f, 0.f}, {static_cast<float>(resized->size.x), static_cast<float>(resized->size.y)});
                window.setView(sf::View(visibleArea));
                windowWidth = resized->size.x;
                windowHeight = resized->size.y;
            }
            else if (const auto* key = event->getIf<sf::Event::KeyPressed>(); key && !ImGui::GetIO().WantCaptureKeyboard && window.hasFocus()) {
                if (key->control && key->code == sf::Keyboard::Key::Z) canvas.undo();
                if (key->control && key->code == sf::Keyboard::Key::Y) canvas.redo();
                if (key->control && key->code == sf::Keyboard::Key::O) openProjectButtonPressed = true;
                if (key->control && key->shift && key->code == sf::Keyboard::Key::S) saveProjectAsButtonPressed = true;
                if (key->control && key->code == sf::Keyboard::Key::S) saveProjectButtonPressed = true;
                if (key->control && key->code == sf::Keyboard::Key::I) saveImageAsButtonPressed = true;
            }
            else if (const auto* wheelScrolled = event->getIf<sf::Event::MouseWheelScrolled>(); wheelScrolled && !ImGui::GetIO().WantCaptureMouse && window.hasFocus()) {
                if (wheelScrolled->wheel == sf::Mouse::Wheel::Vertical) {
                    if (!sf::Keyboard::isKeyPressed(sf::Keyboard::Key::LControl)) canvas.scale *= (wheelScrolled->delta > 0) ? 1.1f : 1 / 1.1f;
                    else canvas.angle += wheelScrolled->delta / 10;
                }
            }
        }

        ImGui::SFML::Update(window, deltaClock.restart());

        sf::Vector2f mouse = window.mapPixelToCoords(sf::Mouse::getPosition(window));
        if (sf::Mouse::isButtonPressed(sf::Mouse::Button::Middle) && !ImGui::GetIO().WantCaptureMouse && window.hasFocus()) {
            sf::Vector2f delta = mouse - mouse0;
            canvas.x += delta.x;
            canvas.y += delta.y;
        }
        mouse0 = mouse;

        window.clear(appBgColor);
        if (!ImGui::GetIO().WantCaptureMouse && window.hasFocus()) {
            if (canvas.handleMouse(&window)) isSaved = false;
        }
        int error = canvas.draw(&window);
        (void)error;

        float r = canvas.selectedThickness * canvas.scale; // cursor
        sf::CircleShape outline(r);
        outline.setOrigin({r, r});
        outline.setPosition(mouse);
        outline.setFillColor(sf::Color::Transparent);
        outline.setOutlineColor(sf::Color::White);
        outline.setOutlineThickness(2);
        window.draw(outline, invertBlend);

        sf::RectangleShape r1({canvasX, windowHeight});  // holy fucking ui (just the boundaries around the canvas)
        r1.setPosition({0, 0});
        sf::RectangleShape r2({windowWidth, canvasY});
        r2.setPosition({0, 0});
        sf::RectangleShape r3({canvasX, windowHeight});
        r3.setPosition({windowWidth - canvasX, 0});
        sf::RectangleShape r4({windowWidth, canvasY});
        r4.setPosition({0, windowHeight - canvasY});
        r1.setFillColor(appBgColor);
        r2.setFillColor(appBgColor);
        r3.setFillColor(appBgColor);
        r4.setFillColor(appBgColor);
        window.draw(r1);
        window.draw(r2);
        window.draw(r3);
        window.draw(r4);
        sf::RectangleShape edges({windowWidth - canvasX * 2, windowHeight - canvasY * 2});
        edges.setPosition({canvasX, canvasY});
        edges.setFillColor(sf::Color::Transparent);
        edges.setOutlineColor(sf::Color::White);
        edges.setOutlineThickness(1);
        window.draw(edges);

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(windowWidth, topBarHeight));
        ImGui::Begin("Tabs", nullptr, lockedFlag | ImGuiWindowFlags_NoTitleBar);
        if (ImGui::Button("File")) {
            fileTab = !fileTab;
        }
        ImGui::End();
        if (fileTab) {
            ImGui::SetNextWindowPos(ImVec2(0, topBarHeight));
            ImGui::Begin("File", nullptr, lockedFlag | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize);
            float full_width = ImGui::GetContentRegionAvail().x;
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
            if (ImGui::Button("Open project", ImVec2(full_width, 0))) openProjectButtonPressed = true;
            if (ImGui::Button("Save project as", ImVec2(full_width, 0))) saveProjectAsButtonPressed = true;
            if (ImGui::Button("Save project", ImVec2(full_width, 0))) saveProjectButtonPressed = true;
            if (ImGui::Button("Save image as", ImVec2(full_width, 0))) saveImageAsButtonPressed = true;
            ImGui::PopStyleVar();
            ImGui::End();
        }

        if (openProjectButtonPressed) {
            auto selection = pfd::open_file("Select a file", ".", {"simplepaint canvas", "*.spt"}).result();
            if (!selection.empty()) {
                promptedProjectPath = selection[0];
                isUserSureNotification = true;
            }
            openProjectButtonPressed = false;
        }
        if (saveProjectAsButtonPressed) {
            auto destination = pfd::save_file("Select a file", ".", {"simplepaint canvas", "*.spt"}, pfd::opt::force_overwrite).result();
            std::filesystem::path destinationPath(destination);
            canvas.saveLayersToFile(destinationPath.parent_path().string(), destinationPath.stem().string());
            isSaved = true;
            currentProjectPath = destination;
            rewriteCache(currentProjectPath);
            saveProjectAsButtonPressed = false;
        }
        if (saveProjectButtonPressed) {
            if (currentProjectPath == "") {
                auto destination = pfd::save_file("Select a file", ".", {"simplepaint canvas", "*.spt"}, pfd::opt::force_overwrite).result();
                std::filesystem::path destinationPath(destination);
                canvas.saveLayersToFile(destinationPath.parent_path().string(), destinationPath.stem().string());
                currentProjectPath = destination;
                rewriteCache(currentProjectPath);
                isSaved = true;
            } else {
                std::filesystem::path destinationPath(currentProjectPath);
                canvas.saveLayersToFile(destinationPath.parent_path().string(), destinationPath.stem().string());
                isSaved = true;
            }
            saveProjectButtonPressed = false;
        }
        if (saveImageAsButtonPressed) {
            auto destination = pfd::save_file("Select a file", ".", {"Images", "*.png"}, pfd::opt::force_overwrite).result();
            std::filesystem::path destinationPath(destination);
            canvas.saveResultToFile(destinationPath.parent_path().string(), destinationPath.filename().string());
            saveImageAsButtonPressed = false;
        }

        if (isUserSureNotification) {
            if (!isSaved) {
                ImGui::SetNextWindowPos(ImVec2(windowWidth / 2 - confirmationNotificationWidth / 2, windowHeight / 2 - confirmationNotificationHeight / 2));
                ImGui::SetNextWindowSize(ImVec2(confirmationNotificationWidth, confirmationNotificationHeight));
                ImGui::Begin("Are you sure?", nullptr, lockedFlag);
                ImGui::Text("All unsaved changes will be lost.");
                if (ImGui::Button("Don't save")) {
                    std::filesystem::path path(promptedProjectPath);
                    canvas.loadLayersFromFile(path.parent_path().string(), path.filename().string());
                    currentProjectPath = promptedProjectPath;
                    rewriteCache(currentProjectPath);
                    promptedProjectPath = "";
                    isUserSureNotification = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Save")) {
                    auto destination = pfd::save_file("Select a file", ".", {"simplepaint canvas", "*.spt"}, pfd::opt::force_overwrite).result();
                    std::filesystem::path destinationPath(destination);
                    canvas.saveLayersToFile(destinationPath.parent_path().string(), destinationPath.stem().string());
                    std::filesystem::path path(promptedProjectPath);
                    canvas.loadLayersFromFile(path.parent_path().string(), path.filename().string());
                    currentProjectPath = promptedProjectPath;
                    rewriteCache(currentProjectPath);
                    promptedProjectPath = "";
                    isUserSureNotification = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    promptedProjectPath = "";
                    isUserSureNotification = false;
                }
                ImGui::End();
            } else {
                std::filesystem::path path(promptedProjectPath);
                canvas.loadLayersFromFile(path.parent_path().string(), path.filename().string());
                currentProjectPath = promptedProjectPath;
                rewriteCache(currentProjectPath);
                promptedProjectPath = "";
                isUserSureNotification = false;
            }
        }

        ImGui::SetNextWindowPos(ImVec2(0, canvasY));
        ImGui::SetNextWindowSize(ImVec2(canvasX - 1, 0));
        ImGui::Begin("Canvas Settings", nullptr, lockedFlag | ImGuiWindowFlags_NoBringToFrontOnFocus);
        float bgcol[4] = {canvas.bgColor.r / 255.f, canvas.bgColor.g / 255.f, canvas.bgColor.b / 255.f, canvas.bgColor.a / 255.f};
        if (ImGui::ColorPicker4("Background", bgcol)) canvas.previewBgColor(sf::Color(bgcol[0] * 255, bgcol[1] * 255, bgcol[2] * 255, bgcol[3] * 255));
        if (ImGui::IsItemDeactivatedAfterEdit()) canvas.commitBgColor();
        ImGui::End();

        ImGui::SetNextWindowPos(ImVec2(windowWidth - canvasX + 1, canvasY), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(canvasX - 1, 0));
        ImGui::Begin("Brush settings", nullptr, lockedFlag | ImGuiWindowFlags_NoBringToFrontOnFocus);
        int thickness = canvas.selectedThickness;
        if (ImGui::SliderInt("Thickness", &thickness, 1, 100)) canvas.changeThickness(thickness);
        float col[4] = {canvas.selectedColor.r / 255.f, canvas.selectedColor.g / 255.f, canvas.selectedColor.b / 255.f, canvas.selectedColor.a / 255.f};
        if (ImGui::ColorPicker4("Color", col)) canvas.changeColor(sf::Color(col[0] * 255, col[1] * 255, col[2] * 255, col[3] * 255));
        bool eraser = canvas.currentStroke.isEraser;
        if (ImGui::Checkbox("Eraser", &eraser)) canvas.currentStroke.isEraser = eraser;
        ImGui::Checkbox("Bucket fill", &canvas.isBucketFillSelected);
        ImGui::SliderFloat("Smoothing", &canvas.smoothing, 0.f, 0.9f);
        ImGui::SliderFloat("Hardness", &canvas.currentStroke.hardness, 0.f, 1.f);
        ImGui::SliderFloat("Flow", &canvas.currentStroke.flow, 0.05f, 1.f);
        ImGui::Text("Max fill color delta");
        ImGui::SliderFloat("##", &canvas.bucketFillMaxColorDifference, 0.f, 255.f);
        int height1 = ImGui::GetWindowHeight();
        ImGui::End();

        ImGui::SetNextWindowPos(ImVec2(windowWidth - canvasX + 1, canvasY + height1));
        ImGui::SetNextWindowSize(ImVec2(canvasX - 1, windowHeight - canvasY * 2 - height1));
        ImGui::Begin("Layers", nullptr, lockedFlag | ImGuiWindowFlags_NoBringToFrontOnFocus);
        if (ImGui::Button("Add new")) canvas.changeLayer(canvas.addLayer());
        int moveFrom = -1;
        int moveDir = 0;
        int deleteId = -1;
        for (int i = static_cast<int>(canvas.layerOrder.size()) - 1; i >= 0; i--) {
            int id = canvas.layerOrder[i];
            ImGui::PushID(id);
            std::string name = "Layer " + std::to_string(id);
            if (ImGui::Selectable(name.c_str(), canvas.selectedLayer == id, 0, ImVec2(120, 0))) canvas.changeLayer(id);
            float previewWidth = ImGui::CalcItemWidth();
            ImGui::SameLine();
            if (ImGui::ArrowButton("up", ImGuiDir_Up)) { moveFrom = i; moveDir = +1; }
            ImGui::SameLine();
            if (ImGui::ArrowButton("down", ImGuiDir_Down)) { moveFrom = i; moveDir = -1; }
            ImGui::SameLine();
            if (ImGui::Button("X")) deleteId = id;
            ImGui::SameLine();
            Layer& layer = canvas.layers.at(id);
            bool isVisible = !layer.hidden;
            if (ImGui::Checkbox("##hidden", &isVisible)) layer.hidden = !isVisible;
            sf::Vector2f previewSize(previewWidth, previewWidth * canvas.height / canvas.width);
            ImVec2 corner = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(corner, ImVec2(corner.x + previewSize.x, corner.y + previewSize.y), IM_COL32(255, 255, 255, 255));
            ImGui::Image(layer.texture, previewSize);
            ImGui::SliderFloat("Opacity", &layer.opacity, 0, 1);
            if (ImGui::BeginCombo("Blend", layerBlendModes[layer.blendIndex].name)) {
                for (int n = 0; n < layerBlendModeCount; n++) {
                    bool isCurrent = layer.blendIndex == n;
                    if (ImGui::Selectable(layerBlendModes[n].name, isCurrent)) layer.blendIndex = n;
                    if (isCurrent) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::PopID();
        }
        if (moveFrom != -1) canvas.moveLayer(moveFrom, moveDir);
        if (deleteId != -1) canvas.deleteLayer(deleteId);
        ImGui::End();

        ImGui::SFML::Render(window);
        window.display();
    }

    ImGui::SFML::Shutdown();
    return 0;
}

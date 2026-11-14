#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <optional>
#include <algorithm>
#include <map>
#include <cmath>

#include <SFML/Graphics.hpp>
#include <nlohmann/json.hpp>

#include "imgui/imgui.h"
#include "imgui/imgui-SFML.h"

using json = nlohmann::json;

void blendPixel(sf::Image& image, sf::Vector2u pos, sf::Color src) {
    if (src.a == 255) { image.setPixel(pos, src); return; }
    sf::Color dst = image.getPixel(pos);
    float sa = src.a / 255.f;
    float da = dst.a / 255.f;
    float outA = sa + da * (1 - sa);
    if (outA <= 0) { image.setPixel(pos, sf::Color::Transparent); return; }
    auto mix = [&](std::uint8_t s, std::uint8_t d) {
        return static_cast<std::uint8_t>(std::round((s * sa + d * da * (1 - sa)) / outA));
    };
    image.setPixel(pos, sf::Color(mix(src.r, dst.r), mix(src.g, dst.g), mix(src.b, dst.b),
                                  static_cast<std::uint8_t>(std::round(outA * 255))));
}

void applyCoverage(sf::Image& image, int px, int py, float coverage, sf::Color color,
                   bool erase, std::vector<std::uint8_t>& covered) {
    int imgWidth = static_cast<int>(image.getSize().x);
    std::uint8_t& done = covered[static_cast<size_t>(py) * imgWidth + px];
    std::uint8_t target = static_cast<std::uint8_t>(std::round(coverage * 255));
    if (target <= done) return;
    float before = done / 255.f;
    float after = target / 255.f;
    done = target;

    sf::Vector2u pos(static_cast<unsigned>(px), static_cast<unsigned>(py));
    if (erase) {
        sf::Color dst = image.getPixel(pos);
        float keep = (1 - after) / (1 - before);
        dst.a = static_cast<std::uint8_t>(std::round(dst.a * keep));
        image.setPixel(pos, dst);
    } else {
        float colorAlpha = color.a / 255.f;
        float a1 = before * colorAlpha;
        float a2 = after * colorAlpha;
        if (a1 >= 1) return;
        float extra = (a2 - a1) / (1 - a1);
        blendPixel(image, pos, sf::Color(color.r, color.g, color.b,
                                         static_cast<std::uint8_t>(std::round(extra * 255))));
    }
}

void drawSegment(sf::Image& image, sf::Vector2f a, float ra, sf::Vector2f b, float rb,
                 sf::Color color, bool erase, std::vector<std::uint8_t>& covered) {
    float length = (b - a).length();
    float maxPiece = std::max(8.f, 4 * std::max(ra, rb));
    if (length > maxPiece) {
        int pieces = static_cast<int>(std::ceil(length / maxPiece));
        for (int i = 0; i < pieces; i++) {
            float t0 = static_cast<float>(i) / pieces, t1 = static_cast<float>(i + 1) / pieces;
            drawSegment(image, a + (b - a) * t0, ra + (rb - ra) * t0,
                               a + (b - a) * t1, ra + (rb - ra) * t1, color, erase, covered);
        }
        return;
    }
    if (ra <= 0 && rb <= 0) return;

    int imgWidth = static_cast<int>(image.getSize().x);
    int imgHeight = static_cast<int>(image.getSize().y);
    float rMax = std::max(ra, rb);
    int left = std::max(0, static_cast<int>(std::floor(std::min(a.x, b.x) - rMax - 1)));
    int right = std::min(imgWidth - 1, static_cast<int>(std::ceil(std::max(a.x, b.x) + rMax + 1)));
    int top = std::max(0, static_cast<int>(std::floor(std::min(a.y, b.y) - rMax - 1)));
    int bottom = std::min(imgHeight - 1, static_cast<int>(std::ceil(std::max(a.y, b.y) + rMax + 1)));

    sf::Vector2f ab = b - a;
    float abLength2 = ab.x * ab.x + ab.y * ab.y;

    for (int py = top; py <= bottom; ++py) {
        for (int px = left; px <= right; ++px) {
            if (covered[static_cast<size_t>(py) * imgWidth + px] == 255) continue;
            sf::Vector2f p(px + 0.5f, py + 0.5f);
            float t = abLength2 > 0 ? std::clamp(((p - a).x * ab.x + (p - a).y * ab.y) / abLength2, 0.f, 1.f) : 0.f;
            sf::Vector2f d = p - (a + ab * t);
            float radius = ra + (rb - ra) * t;
            float d2 = d.x * d.x + d.y * d.y;
            if (d2 >= (radius + 0.5f) * (radius + 0.5f)) continue;
            float inner = radius - 0.5f;
            float coverage = (inner > 0 && d2 <= inner * inner) ? 1.f
                           : std::clamp(radius + 0.5f - std::sqrt(d2), 0.f, 1.f);
            if (coverage > 0) applyCoverage(image, px, py, coverage, color, erase, covered);
        }
    }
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

    void renderPiece(sf::Image& image, size_t i, std::vector<std::uint8_t>& covered) const {
        size_t from = i == 0 ? 0 : i - 1;
        drawSegment(image, points[from], thickness[from], points[i], thickness[i], color, isEraser, covered);
    }

    void render(sf::Image& image, std::vector<std::uint8_t>& covered) const {
        for (size_t i = 0; i < points.size(); i++) renderPiece(image, i, covered);
    }
};

struct State {
    size_t strokeCount;
    sf::Color bgColor;
    std::vector<int> layerOrder;
};

struct Layer { sf::Image baked; sf::Image live; };

struct UndoPatch {
    sf::Vector2u position;
    sf::Image pixels;
};

class Canvas {
public:
    int width, height;
    int x, y;
    sf::Color bgColor;
    std::map<int, Layer> layers;
    std::vector<int> layerOrder;
    std::vector<Stroke> strokes;
    std::vector<UndoPatch> patches;
    sf::Image strokeStartImage;
    float smoothing = 0.5f;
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
    std::vector<std::uint8_t> strokeMask;

    float angle = 0;
    float scale = 1;

    std::vector<State> saveStates;
    size_t currentState = 0;
    static constexpr size_t maxUndo = 50;

    sf::RenderTexture composite;

    Canvas(int width_, int height_, sf::Color bgColor_, int x_ = 0, int y_ = 0) {
        width = width_;
        height = height_;
        bgColor = bgColor_;
        x = x_;
        y = y_;
        strokeMask.assign(static_cast<size_t>(width) * height, 0);
        getLayer(0);
        saveStates.push_back({0, bgColor, layerOrder});
        if (!composite.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}))
            std::cerr << "Failed to create the canvas render texture." << std::endl;
        //composite.setSmooth(true);
    }

    Layer& getLayer(int layer) {
        auto it = layers.find(layer);
        if (it == layers.end()) {
            it = layers.emplace(layer, Layer{}).first;
            it->second.baked.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}, sf::Color::Transparent);
            it->second.live.resize({static_cast<unsigned>(width), static_cast<unsigned>(height)}, sf::Color::Transparent);
            layerOrder.push_back(layer);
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

    void handleMouse(sf::RenderWindow* window) {
        sf::Vector2f mouse = window->mapPixelToCoords(sf::Mouse::getPosition(*window));
        sf::Vector2f local = getTransform().getInverse().transformPoint(mouse);
        bool inside = local.x >= 0 && local.y >= 0 && local.x < width && local.y < height;

        if (sf::Mouse::isButtonPressed(sf::Mouse::Button::Left) && inside) {
            if (!isPainting) beginStroke(local);
            else continueStroke(local);
        } else if (isPainting) {
            endStroke();
        }
    }

    void beginStroke(sf::Vector2f position) {
        strokeCount++;
        currentStroke.id = strokeCount;
        std::fill(strokeMask.begin(), strokeMask.end(), 0);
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
        currentStroke.renderPiece(getLayer(currentStroke.layer).live, currentStroke.points.size() - 1, strokeMask);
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

    UndoPatch makePatch(const Stroke& stroke, const sf::Image& before) const {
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
                std::fill(strokeMask.begin(), strokeMask.end(), 0);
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
            std::fill(strokeMask.begin(), strokeMask.end(), 0);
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
            std::fill(strokeMask.begin(), strokeMask.end(), 0);
            stroke.render(getLayer(stroke.layer).live, strokeMask);
        }
        if (isPainting) {
            std::fill(strokeMask.begin(), strokeMask.end(), 0);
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
            const Layer& layer = layers.at(id);
            sf::Texture texture;
            if (!texture.loadFromImage(layer.live)) {
                std::cout << "Failed to convert layer " << id << " to texture." << std::endl;
                return 2;
            }
            sf::Sprite sprite(texture);
            composite.draw(sprite);
        }
        composite.display();

        sf::RenderStates states(getTransform());
        sf::Sprite canvasSprite(composite.getTexture());
        window->draw(canvasSprite, states);
        return 0;
    }
};

int main()
{
    // read settings file
    std::ifstream fsSettings("Resources/settings.json");
    if (!fsSettings.is_open()) {
        std::cout << "Failed to open settings file." << std::endl;
        return 1;
    }
    std::string version;
    try {
        json data = json::parse(fsSettings);
        // load settings
        version = data["version"];
    }
    catch (const json::exception& e) {
        std::cerr << "Settings error: " << e.what() << std::endl;
    }

    unsigned windowWidth = 1600;
    unsigned windowHeight = 900;
    int canvasWidth = 1080;
    int canvasHeight = 720;
    Canvas canvas(canvasWidth, canvasHeight, sf::Color::White, (windowWidth * 0.325) / 2, (windowHeight * 0.2) / 2);
    canvas.render();

    sf::Color appBgColor = sf::Color(12, 4, 15);
    sf::BlendMode invertBlend(sf::BlendMode::Factor::OneMinusDstColor, sf::BlendMode::Factor::OneMinusSrcColor, sf::BlendMode::Equation::Add);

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
            else if (const auto* key = event->getIf<sf::Event::KeyPressed>(); key && !ImGui::GetIO().WantCaptureKeyboard) {
                if (key->control && key->code == sf::Keyboard::Key::Z) canvas.undo();
                if (key->control && key->code == sf::Keyboard::Key::Y) canvas.redo();
            }
            else if (const auto* wheelScrolled = event->getIf<sf::Event::MouseWheelScrolled>(); wheelScrolled && !ImGui::GetIO().WantCaptureMouse) {
                if (wheelScrolled->wheel == sf::Mouse::Wheel::Vertical) {
                    if (!sf::Keyboard::isKeyPressed(sf::Keyboard::Key::LControl)) canvas.scale *= (wheelScrolled->delta > 0) ? 1.1f : 1 / 1.1f;
                    else canvas.angle += wheelScrolled->delta / 10;
                }
            }
        }

        ImGui::SFML::Update(window, deltaClock.restart());

        //float col[4] = { canvas.bgColor.r / 255.f, canvas.bgColor.g / 255.f,
        //         canvas.bgColor.b / 255.f, canvas.bgColor.a / 255.f };
        //ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_Always);
        //ImGui::Begin("BG color", nullptr, lockedFlag);
        //if (ImGui::ColorEdit4("", col))
        //    canvas.previewBgColor(sf::Color(col[0] * 255, col[1] * 255, col[2] * 255, col[3] * 255));
        //if (ImGui::IsItemDeactivatedAfterEdit())
        //    canvas.commitBgColor();
        //ImGui::End();

        sf::Vector2f mouse = window.mapPixelToCoords(sf::Mouse::getPosition(window));
        if (sf::Mouse::isButtonPressed(sf::Mouse::Button::Middle) && !ImGui::GetIO().WantCaptureMouse) {
            sf::Vector2f delta = mouse - mouse0;
            canvas.x += delta.x;
            canvas.y += delta.y;
        }
        mouse0 = mouse;

        window.clear(appBgColor);
        if (!ImGui::GetIO().WantCaptureMouse) canvas.handleMouse(&window);
        int error = canvas.draw(&window);
        (void)error;

        float r = canvas.selectedThickness * canvas.scale;
        sf::CircleShape outline(r);
        outline.setOrigin({r, r});
        outline.setPosition(mouse);
        outline.setFillColor(sf::Color::Transparent);
        outline.setOutlineColor(sf::Color::White);
        outline.setOutlineThickness(2);
        window.draw(outline, invertBlend);

        sf::RectangleShape r1({windowWidth * 0.325 / 2, windowHeight});
        r1.setPosition({0, 0});
        sf::RectangleShape r2({windowWidth, windowHeight * 0.2 / 2});
        r2.setPosition({0, 0});
        sf::RectangleShape r3({windowWidth * 0.325 / 2, windowHeight});
        r3.setPosition({windowWidth - windowWidth * 0.325 / 2, 0});
        sf::RectangleShape r4({windowWidth, windowHeight * 0.2 / 2});
        r4.setPosition({0, windowHeight - windowHeight * 0.2 / 2});
        r1.setFillColor(appBgColor);
        r2.setFillColor(appBgColor);
        r3.setFillColor(appBgColor);
        r4.setFillColor(appBgColor);
        window.draw(r1);
        window.draw(r2);
        window.draw(r3);
        window.draw(r4);
        sf::RectangleShape edges({windowWidth * 0.675, windowHeight * 0.8});
        edges.setPosition({windowWidth * 0.325 / 2, windowHeight * 0.2 / 2});
        edges.setFillColor(sf::Color::Transparent);
        edges.setOutlineColor(sf::Color::White);
        edges.setOutlineThickness(1);
        window.draw(edges);

        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(windowWidth * 0.325 / 2 - 1, 0));
        ImGui::Begin("Brush settings", nullptr, lockedFlag);
        int thickness = canvas.selectedThickness;
        if (ImGui::SliderInt("Thickness", &thickness, 1, 100)) canvas.changeThickness(thickness);
        float col[4] = {canvas.selectedColor.r / 255.f, canvas.selectedColor.g / 255.f, canvas.selectedColor.b / 255.f, canvas.selectedColor.a / 255.f};
        if (ImGui::ColorPicker4("Color", col)) canvas.changeColor(sf::Color(col[0] * 255, col[1] * 255, col[2] * 255, col[3] * 255));
        bool eraser = canvas.currentStroke.isEraser;
        if (ImGui::Checkbox("Eraser", &eraser)) canvas.currentStroke.isEraser = eraser;
        ImGui::SliderFloat("Stroke smoothing", &canvas.smoothing, 0.f, 0.9f);
        int height = ImGui::GetWindowHeight();
        ImGui::End();

        ImGui::SetNextWindowPos(ImVec2(0, height));
        ImGui::SetNextWindowSize(ImVec2(windowWidth * 0.325 / 2 - 1, 0));
        ImGui::Begin("Layers", nullptr, lockedFlag);
        if (ImGui::Button("Add new")) canvas.changeLayer(canvas.addLayer());
        int moveFrom = -1;
        int moveDir = 0;
        int deleteId = -1;
        for (int i = static_cast<int>(canvas.layerOrder.size()) - 1; i >= 0; i--) {
            int id = canvas.layerOrder[i];
            ImGui::PushID(id);
            std::string name = "Layer " + std::to_string(id);
            if (ImGui::Selectable(name.c_str(), canvas.selectedLayer == id, 0, ImVec2(120, 0))) canvas.changeLayer(id);
            ImGui::SameLine();
            if (ImGui::ArrowButton("up", ImGuiDir_Up)) { moveFrom = i; moveDir = +1; }
            ImGui::SameLine();
            if (ImGui::ArrowButton("down", ImGuiDir_Down)) { moveFrom = i; moveDir = -1; }
            ImGui::SameLine();
            if (ImGui::Button("X")) deleteId = id;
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

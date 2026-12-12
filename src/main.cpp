// Main Level Replacer - Geode v6 / GD 2.2091
//
// Replaces official main levels (1-22) with a level from a .gmd/.txt file or
// from your created levels (LocalLevelManager). Config lives in:
//   <mod save dir>/replacements.json
//   <mod save dir>/levels/main_<id>.txt   (snapshot of the replacement level string)

#include <Geode/Geode.hpp>
#include <Geode/modify/GameLevelManager.hpp>
#include <Geode/modify/LevelSelectLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/file.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace geode::prelude;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
namespace {
    constexpr int kFirstMainLevel = 1;
    constexpr int kLastMainLevel = 22;

    // GJGameLevel fields are either plain ints or SeedValueRSV-style wrappers
    // depending on the field; these two helpers work with both.
    template <class T>
    int fieldToInt(T const& f) {
        if constexpr (requires { f.value(); }) {
            return static_cast<int>(f.value());
        }
        else {
            return static_cast<int>(f);
        }
    }

    template <class T>
    void setIntField(T& f, int v) {
        f = v;
    }

    std::string trimCopy(std::string s) {
        auto notSpace = [](unsigned char c) { return !std::isspace(c); };
        s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
        s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
        return s;
    }

    struct DifficultyPreset {
        char const* label;
        int difficulty;      // GJDifficulty value (1-5 normal faces, 6 = demon)
        bool demon;
        int demonDifficulty; // 3 easy, 4 medium, 0 hard, 5 insane, 6 extreme
    };

    constexpr DifficultyPreset kPresets[] = {
        {"Easy", 1, false, 0},
        {"Normal", 2, false, 0},
        {"Hard", 3, false, 0},
        {"Harder", 4, false, 0},
        {"Insane", 5, false, 0},
        {"Easy Demon", 6, true, 3},
        {"Medium Demon", 6, true, 4},
        {"Hard Demon", 6, true, 0},
        {"Insane Demon", 6, true, 5},
        {"Extreme Demon", 6, true, 6},
    };
    constexpr int kPresetCount = static_cast<int>(std::size(kPresets));

    int presetIndexFor(int difficulty, bool demon, int demonDifficulty) {
        for (int i = 0; i < kPresetCount; ++i) {
            auto const& p = kPresets[i];
            if (demon || difficulty >= 6) {
                if (p.demon && p.demonDifficulty == demonDifficulty) return i;
            }
            else if (!p.demon && p.difficulty == difficulty) {
                return i;
            }
        }
        return 2; // Hard
    }
}

// ---------------------------------------------------------------------------
// Replacement storage / logic
// ---------------------------------------------------------------------------
namespace replacer {
    struct Replacement {
        std::optional<std::string> name;
        std::optional<int> stars;
        std::optional<int> difficulty;
        std::optional<bool> demon;
        std::optional<int> demonDifficulty;
        std::optional<int> audioTrack; // JSON-only
        std::optional<int> songID;     // JSON-only
        std::string source = "none";   // "none" | "file" | "local"
        std::string file;              // file name inside <save dir>/levels
        std::string localName;         // name of a level in LocalLevelManager
    };

    struct LevelData {
        std::string levelString;
        std::optional<std::string> name;
    };

    struct State {
        bool loaded = false;
        std::map<int, Replacement> entries;
        std::map<int, std::string> stringCache;
    };

    State& state() {
        static State s;
        return s;
    }

    auto configPath() { return Mod::get()->getSaveDir() / "replacements.json"; }
    auto levelsDir() { return Mod::get()->getSaveDir() / "levels"; }

    std::string snapshotName(int id) { return fmt::format("main_{}.txt", id); }

    bool safeFileName(std::string const& n) {
        return !n.empty() && n.find_first_of("/\\") == std::string::npos && n.find("..") == std::string::npos;
    }

    // ----- JSON helpers (never throw / never assume) -----
    std::optional<std::string> jsonString(matjson::Value const& o, std::string_view k) {
        if (!o.contains(k)) return std::nullopt;
        auto r = o[k].asString();
        if (r.isErr()) return std::nullopt;
        return std::string(r.unwrap());
    }

    std::optional<int> jsonInt(matjson::Value const& o, std::string_view k) {
        if (!o.contains(k)) return std::nullopt;
        auto r = o[k].asInt();
        if (r.isErr()) return std::nullopt;
        return static_cast<int>(r.unwrap());
    }

    std::optional<bool> jsonBool(matjson::Value const& o, std::string_view k) {
        if (!o.contains(k)) return std::nullopt;
        auto r = o[k].asBool();
        if (r.isErr()) return std::nullopt;
        return r.unwrap();
    }

    Replacement fromJson(matjson::Value const& o) {
        Replacement r;
        r.name = jsonString(o, "name");
        r.stars = jsonInt(o, "stars");
        r.difficulty = jsonInt(o, "difficulty");
        r.demon = jsonBool(o, "demon");
        r.demonDifficulty = jsonInt(o, "demonDifficulty");
        r.audioTrack = jsonInt(o, "audioTrack");
        r.songID = jsonInt(o, "songID");
        r.source = jsonString(o, "source").value_or("none");
        r.file = jsonString(o, "file").value_or("");
        r.localName = jsonString(o, "localName").value_or("");

        if (r.source != "none" && r.source != "file" && r.source != "local") r.source = "none";
        if (r.stars) r.stars = std::clamp(*r.stars, 0, 99);
        if (r.difficulty) r.difficulty = std::clamp(*r.difficulty, 0, 6);
        if (r.demonDifficulty) r.demonDifficulty = std::clamp(*r.demonDifficulty, 0, 6);
        if (!safeFileName(r.file)) r.file.clear();
        return r;
    }

    matjson::Value toJson(Replacement const& r) {
        auto o = matjson::Value::object();
        if (r.name) o["name"] = *r.name;
        if (r.stars) o["stars"] = *r.stars;
        if (r.difficulty) o["difficulty"] = *r.difficulty;
        if (r.demon) o["demon"] = *r.demon;
        if (r.demonDifficulty) o["demonDifficulty"] = *r.demonDifficulty;
        if (r.audioTrack) o["audioTrack"] = *r.audioTrack;
        if (r.songID) o["songID"] = *r.songID;
        o["source"] = r.source;
        if (!r.file.empty()) o["file"] = r.file;
        if (!r.localName.empty()) o["localName"] = r.localName;
        return o;
    }

    // ----- config load/save -----
    void load() {
        auto& s = state();
        if (s.loaded) return;
        s.loaded = true;
        s.entries.clear();
        s.stringCache.clear();

        auto read = file::readString(configPath());
        if (read.isErr()) return; // first run: no config yet

        auto parsed = matjson::parse(read.unwrap());
        if (parsed.isErr()) {
            log::warn("replacements.json is malformed, ignoring it");
            return;
        }
        auto root = parsed.unwrap();
        if (!root.isObject()) {
            log::warn("replacements.json root is not an object, ignoring it");
            return;
        }
        for (int id = kFirstMainLevel; id <= kLastMainLevel; ++id) {
            auto key = std::to_string(id);
            if (!root.contains(key)) continue;
            auto const& entry = root[key];
            if (!entry.isObject()) continue;
            s.entries[id] = fromJson(entry);
        }
    }

    bool save() {
        auto root = matjson::Value::object();
        for (auto const& [id, r] : state().entries) {
            root[std::to_string(id)] = toJson(r);
        }
        (void)file::createDirectoryAll(Mod::get()->getSaveDir());
        auto res = file::writeString(configPath(), root.dump());
        if (res.isErr()) {
            log::error("Failed to write replacements.json");
            return false;
        }
        return true;
    }

    Replacement const* find(int id) {
        load();
        auto& e = state().entries;
        auto it = e.find(id);
        return it == e.end() ? nullptr : &it->second;
    }

    bool setEntry(int id, Replacement r) {
        load();
        state().entries[id] = std::move(r);
        state().stringCache.erase(id);
        return save();
    }

    bool removeEntry(int id) {
        load();
        state().entries.erase(id);
        state().stringCache.erase(id);
        return save();
    }

    // ----- level data parsing -----
    std::optional<std::string> plistString(std::string const& xml, std::string const& key) {
        auto tag = "<k>" + key + "</k>";
        auto kpos = xml.find(tag);
        if (kpos == std::string::npos) return std::nullopt;
        auto from = kpos + tag.size();
        auto open = xml.find("<s>", from);
        if (open == std::string::npos) return std::nullopt;
        // only whitespace allowed between the key and its <s> value
        for (auto i = from; i < open; ++i) {
            if (!std::isspace(static_cast<unsigned char>(xml[i]))) return std::nullopt;
        }
        auto close = xml.find("</s>", open);
        if (close == std::string::npos) return std::nullopt;
        return xml.substr(open + 3, close - (open + 3));
    }

    // Accepts a .gmd (plist) or a raw level string (compressed or not).
    std::optional<LevelData> parseLevelData(std::string raw) {
        raw = trimCopy(std::move(raw));
        if (raw.empty()) return std::nullopt;

        LevelData out;
        std::string data;
        if (raw.find("<k>k4</k>") != std::string::npos) {
            auto k4 = plistString(raw, "k4");
            if (!k4) return std::nullopt;
            data = trimCopy(*k4);
            out.name = plistString(raw, "k2");
        }
        else {
            data = raw;
        }

        if (data.size() < 8) return std::nullopt;
        if (data.find_first_of("<>\r\n\t ") != std::string::npos) return std::nullopt;

        if (data.rfind("kS", 0) == 0) {
            // uncompressed level string -> compress like the editor does
            std::string packed = ZipUtils::compressString(data, false, 0);
            if (packed.empty()) return std::nullopt;
            data = std::move(packed);
        }
        out.levelString = std::move(data);
        return out;
    }

    bool writeSnapshot(int id, std::string const& levelString) {
        (void)file::createDirectoryAll(levelsDir());
        auto res = file::writeString(levelsDir() / snapshotName(id), levelString);
        return res.isOk();
    }

    std::optional<std::string> readSnapshot(std::string const& fileName) {
        if (!safeFileName(fileName)) return std::nullopt;
        auto r = file::readString(levelsDir() / fileName);
        if (r.isErr()) return std::nullopt;
        auto d = parseLevelData(r.unwrap());
        if (!d) return std::nullopt;
        return d->levelString;
    }

    // ----- LocalLevelManager access -----
    std::vector<GJGameLevel*> localLevels() {
        std::vector<GJGameLevel*> out;
        auto* mgr = LocalLevelManager::sharedState();
        if (!mgr || !mgr->m_localLevels) return out;
        for (auto* lvl : CCArrayExt<GJGameLevel*>(mgr->m_localLevels)) {
            if (!lvl) continue;
            std::string s = lvl->m_levelString;
            if (s.empty()) continue;
            out.push_back(lvl);
        }
        return out;
    }

    std::optional<std::string> findLocalLevelString(std::string const& name) {
        for (auto* lvl : localLevels()) {
            std::string n = lvl->m_levelName;
            if (n == name) {
                std::string s = lvl->m_levelString;
                return s;
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> resolveLevelString(int id, Replacement const& r) {
        if (r.source == "local") {
            if (auto s = findLocalLevelString(r.localName)) return s; // live data first
        }
        if (r.source == "local" || r.source == "file") {
            auto& cache = state().stringCache;
            if (auto it = cache.find(id); it != cache.end()) return it->second;
            if (auto s = readSnapshot(r.file.empty() ? snapshotName(id) : r.file)) {
                cache[id] = *s;
                return s;
            }
        }
        return std::nullopt;
    }

    void apply(GJGameLevel* level, int id, bool dontGetLevelString) {
        if (!level) return;
        auto const* r = find(id);
        if (!r) return;

        if (r->name && !r->name->empty()) level->m_levelName = *r->name;
        if (r->stars) setIntField(level->m_stars, *r->stars);
        if (r->audioTrack) level->m_audioTrack = *r->audioTrack;
        if (r->songID) level->m_songID = *r->songID;
        if (r->difficulty) {
            level->m_difficulty = static_cast<GJDifficulty>(*r->difficulty);
            bool demon = r->demon.value_or(*r->difficulty >= 6);
            setIntField(level->m_demon, demon ? 1 : 0);
            level->m_demonDifficulty = r->demonDifficulty.value_or(0);
            level->m_autoLevel = false;
        }
        if (!dontGetLevelString) {
            if (auto s = resolveLevelString(id, *r)) {
                level->m_levelString = *s;
            }
        }
    }
}

using replacer::Replacement;

// ---------------------------------------------------------------------------
// GameLevelManager hook
// ---------------------------------------------------------------------------
class $modify(ReplacerGameLevelManager, GameLevelManager) {
    GJGameLevel* getMainLevel(int levelID, bool dontGetLevelString) {
        // Original first: keeps metadata, progress tracking, etc. intact.
        auto* level = GameLevelManager::getMainLevel(levelID, dontGetLevelString);
        if (!level) return level;
        if (levelID >= kFirstMainLevel && levelID <= kLastMainLevel) {
            replacer::apply(level, levelID, dontGetLevelString);
        }
        return level;
    }
};

// ---------------------------------------------------------------------------
// Popups
// ---------------------------------------------------------------------------
class ReplacePopup;

static void reopenLevelSelect(int page) {
    auto scene = LevelSelectLayer::scene(page);
    CCDirector::get()->replaceScene(CCTransitionFade::create(0.3f, scene));
}

static ButtonSprite* makeButtonSprite(char const* text, int width, char const* texture = "GJ_button_01.png") {
    return ButtonSprite::create(text, width, true, "bigFont.fnt", texture, 30.f, 0.7f);
}

class ReplacePopup : public Popup {
protected:
    int m_levelID = 1;
    int m_page = 0;
    int m_diffIndex = 2;
    TextInput* m_nameInput = nullptr;
    TextInput* m_starsInput = nullptr;
    CCMenuItemSpriteExtra* m_diffBtn = nullptr;
    CCLabelBMFont* m_statusLabel = nullptr;
    std::optional<Replacement> m_existing;

    // pending (unsaved) level data choice
    std::string m_pendingSource; // "", "file", "local"
    std::string m_pendingLabel;
    std::string m_pendingLocalName;
    std::string m_pendingString;

    bool init(int levelID, int page) {
        if (!Popup::init(380.f, 270.f)) return false;
        m_levelID = levelID;
        m_page = page;
        this->setTitle(fmt::format("Replace Main Level {}", levelID));

        if (auto const* e = replacer::find(levelID)) m_existing = *e;

        // Current values (replacement already applied by the hook, else vanilla)
        std::string name = fmt::format("Level {}", levelID);
        int stars = 0;
        if (auto* lvl = GameLevelManager::sharedState()->getMainLevel(levelID, true)) {
            name = std::string(lvl->m_levelName);
            stars = fieldToInt(lvl->m_stars);
            m_diffIndex = presetIndexFor(
                static_cast<int>(lvl->m_difficulty),
                fieldToInt(lvl->m_demon) != 0,
                static_cast<int>(lvl->m_demonDifficulty)
            );
        }

        auto addLabel = [this](char const* text, CCPoint off, float scale, char const* font = "goldFont.fnt") {
            auto l = CCLabelBMFont::create(text, font);
            l->setScale(scale);
            m_mainLayer->addChildAtPosition(l, Anchor::Center, off);
        };

        addLabel("Name", {0.f, 85.f}, 0.55f);
        m_nameInput = TextInput::create(260.f, "Level name", "bigFont.fnt");
        m_nameInput->setMaxCharCount(30);
        m_nameInput->setString(name);
        m_mainLayer->addChildAtPosition(m_nameInput, Anchor::Center, {0.f, 60.f});

        addLabel("Stars", {-100.f, 30.f}, 0.55f);
        m_starsInput = TextInput::create(90.f, "0", "bigFont.fnt");
        m_starsInput->setCommonFilter(CommonFilter::Uint);
        m_starsInput->setMaxCharCount(2);
        m_starsInput->setString(std::to_string(stars));
        m_mainLayer->addChildAtPosition(m_starsInput, Anchor::Center, {-100.f, 5.f});

        addLabel("Difficulty", {70.f, 30.f}, 0.55f);
        m_diffBtn = CCMenuItemSpriteExtra::create(
            makeButtonSprite(kPresets[m_diffIndex].label, 150, "GJ_button_04.png"),
            this, menu_selector(ReplacePopup::onCycleDifficulty)
        );
        m_buttonMenu->addChildAtPosition(m_diffBtn, Anchor::Center, {70.f, 5.f});

        m_statusLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_statusLabel->setScale(0.7f);
        m_mainLayer->addChildAtPosition(m_statusLabel, Anchor::Center, {0.f, -30.f});
        this->refreshStatus();

        m_buttonMenu->addChildAtPosition(
            CCMenuItemSpriteExtra::create(makeButtonSprite("Pick File", 140), this, menu_selector(ReplacePopup::onPickFile)),
            Anchor::Center, {-85.f, -62.f}
        );
        m_buttonMenu->addChildAtPosition(
            CCMenuItemSpriteExtra::create(makeButtonSprite("My Levels", 140), this, menu_selector(ReplacePopup::onMyLevels)),
            Anchor::Center, {85.f, -62.f}
        );
        m_buttonMenu->addChildAtPosition(
            CCMenuItemSpriteExtra::create(makeButtonSprite("Reset", 140, "GJ_button_06.png"), this, menu_selector(ReplacePopup::onReset)),
            Anchor::Center, {-85.f, -105.f}
        );
        m_buttonMenu->addChildAtPosition(
            CCMenuItemSpriteExtra::create(makeButtonSprite("Save", 140), this, menu_selector(ReplacePopup::onSave)),
            Anchor::Center, {85.f, -105.f}
        );
        return true;
    }

    std::string describeSource() const {
        if (!m_pendingSource.empty()) {
            return fmt::format("Level data: {} (unsaved)", m_pendingLabel);
        }
        if (m_existing && m_existing->source == "file") return "Level data: custom file";
        if (m_existing && m_existing->source == "local") {
            return fmt::format("Level data: \"{}\"", m_existing->localName);
        }
        return "Level data: vanilla";
    }

    void refreshStatus() {
        auto s = describeSource();
        if (s.size() > 60) s = s.substr(0, 57) + "...";
        m_statusLabel->setString(s.c_str());
    }

    void onCycleDifficulty(CCObject*) {
        m_diffIndex = (m_diffIndex + 1) % kPresetCount;
        if (auto* spr = typeinfo_cast<ButtonSprite*>(m_diffBtn->getNormalImage())) {
            spr->setString(kPresets[m_diffIndex].label);
        }
    }

    void onPickFile(CCObject*) {
        file::FilePickOptions opts;
        opts.filters.push_back({"Level files (.gmd, .txt)", {"*.gmd", "*.txt"}});

        Ref<ReplacePopup> self = this;
        async::spawn(file::pick(file::PickMode::OpenFile, opts), [self](auto result) {
            self->handlePicked(std::move(result));
        });
    }

    template <class R>
    void handlePicked(R result) {
        if (result.isErr()) return; // cancelled or failed to open the dialog
        auto path = std::move(result).unwrap();
        if (path.empty()) return;

        auto read = file::readString(path);
        if (read.isErr()) {
            Notification::create("Could not read that file", NotificationIcon::Error)->show();
            return;
        }
        auto data = replacer::parseLevelData(read.unwrap());
        if (!data) {
            Notification::create("Not a valid .gmd / level string file", NotificationIcon::Error)->show();
            return;
        }
        m_pendingSource = "file";
        m_pendingLocalName.clear();
        m_pendingString = std::move(data->levelString);
        m_pendingLabel = data->name.value_or(std::string("picked file"));
        if (data->name && m_nameInput) m_nameInput->setString(*data->name);
        if (m_statusLabel) this->refreshStatus();
    }

    void onMyLevels(CCObject*);

    void onReset(CCObject*) {
        int page = m_page;
        if (!replacer::removeEntry(m_levelID)) {
            Notification::create("Could not write config", NotificationIcon::Error)->show();
            return;
        }
        Notification::create("Level restored to vanilla", NotificationIcon::Success)->show();
        this->onClose(nullptr);
        reopenLevelSelect(page);
    }

    void onSave(CCObject*) {
        int page = m_page;
        Replacement r = m_existing.value_or(Replacement{});

        auto name = trimCopy(m_nameInput->getString());
        r.name = name.empty() ? std::nullopt : std::optional<std::string>(name);

        auto starsStr = trimCopy(m_starsInput->getString());
        if (starsStr.empty()) {
            r.stars = std::nullopt;
        }
        else {
            auto n = numFromString<int>(starsStr);
            if (n.isErr()) {
                Notification::create("Stars must be a number", NotificationIcon::Warning)->show();
                return;
            }
            r.stars = std::clamp(n.unwrap(), 0, 99);
        }

        auto const& preset = kPresets[m_diffIndex];
        r.difficulty = preset.difficulty;
        r.demon = preset.demon;
        r.demonDifficulty = preset.demonDifficulty;

        if (!m_pendingSource.empty()) {
            if (!replacer::writeSnapshot(m_levelID, m_pendingString)) {
                Notification::create("Could not store level data", NotificationIcon::Error)->show();
                return;
            }
            r.source = m_pendingSource;
            r.file = replacer::snapshotName(m_levelID);
            r.localName = m_pendingSource == "local" ? m_pendingLocalName : "";
        }

        if (!replacer::setEntry(m_levelID, std::move(r))) {
            Notification::create("Could not write config", NotificationIcon::Error)->show();
            return;
        }
        Notification::create("Main level replaced", NotificationIcon::Success)->show();
        this->onClose(nullptr);
        reopenLevelSelect(page);
    }

public:
    void setPendingLocal(std::string const& levelName, std::string levelString) {
        m_pendingSource = "local";
        m_pendingLocalName = levelName;
        m_pendingLabel = levelName;
        m_pendingString = std::move(levelString);
        if (m_nameInput) m_nameInput->setString(levelName);
        if (m_statusLabel) this->refreshStatus();
    }

    static ReplacePopup* create(int levelID, int page) {
        auto ret = new ReplacePopup();
        if (ret->init(levelID, page)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class LocalLevelsPopup : public Popup {
protected:
    Ref<ReplacePopup> m_parent;

    bool init(ReplacePopup* parent) {
        if (!Popup::init(340.f, 230.f)) return false;
        m_parent = parent;
        this->setTitle("Pick one of your created levels");

        auto levels = replacer::localLevels();
        auto size = m_mainLayer->getContentSize();

        if (levels.empty()) {
            auto l = CCLabelBMFont::create("No created levels found", "bigFont.fnt");
            l->setScale(0.5f);
            m_mainLayer->addChildAtPosition(l, Anchor::Center);
            return true;
        }

        constexpr float kW = 300.f, kH = 150.f;
        CCPoint origin{(size.width - kW) / 2.f, 20.f};

        auto bg = CCLayerColor::create({0, 0, 0, 90}, kW, kH);
        bg->setPosition(origin);
        m_mainLayer->addChild(bg);

        auto scroll = ScrollLayer::create({kW, kH});
        scroll->setPosition(origin);
        scroll->m_contentLayer->setLayout(
            ColumnLayout::create()
                ->setAxisReverse(true)
                ->setAxisAlignment(AxisAlignment::End)
                ->setAutoGrowAxis(kH)
                ->setGap(4.f)
        );

        for (size_t i = 0; i < levels.size(); ++i) {
            std::string n = levels[i]->m_levelName;
            if (n.empty()) n = "Untitled";
            if (n.size() > 24) n = n.substr(0, 21) + "...";

            auto row = CCMenu::create();
            row->ignoreAnchorPointForPosition(false);
            row->setContentSize({kW, 32.f});
            auto btn = CCMenuItemSpriteExtra::create(
                makeButtonSprite(n.c_str(), 250, "GJ_button_04.png"),
                this, menu_selector(LocalLevelsPopup::onPick)
            );
            btn->setTag(static_cast<int>(i));
            row->addChildAtPosition(btn, Anchor::Center);
            scroll->m_contentLayer->addChild(row);
        }
        scroll->m_contentLayer->updateLayout();
        m_mainLayer->addChild(scroll);
        return true;
    }

    void onPick(CCObject* sender) {
        auto idx = static_cast<size_t>(sender->getTag());
        auto levels = replacer::localLevels(); // re-query: never keep raw pointers around
        if (idx >= levels.size() || !levels[idx]) {
            Notification::create("That level is no longer available", NotificationIcon::Warning)->show();
            return;
        }
        std::string name = levels[idx]->m_levelName;
        std::string str = levels[idx]->m_levelString;
        if (str.empty()) {
            Notification::create("That level has no data", NotificationIcon::Warning)->show();
            return;
        }
        // Store normalized (compressed) string
        if (auto parsed = replacer::parseLevelData(str)) str = parsed->levelString;
        if (m_parent) m_parent->setPendingLocal(name, std::move(str));
        this->onClose(nullptr);
    }

public:
    static LocalLevelsPopup* create(ReplacePopup* parent) {
        auto ret = new LocalLevelsPopup();
        if (ret->init(parent)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

void ReplacePopup::onMyLevels(CCObject*) {
    if (auto p = LocalLevelsPopup::create(this)) p->show();
}

// ---------------------------------------------------------------------------
// LevelSelectLayer hook: adds the button
// ---------------------------------------------------------------------------
class $modify(ReplacerLevelSelectLayer, LevelSelectLayer) {
    bool init(int page) {
        if (!LevelSelectLayer::init(page)) return false;

        auto winSize = CCDirector::get()->getWinSize();

        auto spr = CCSprite::createWithSpriteFrameName("GJ_optionsBtn_001.png");
        if (!spr) spr = CCSprite::createWithSpriteFrameName("GJ_editBtn_001.png");
        if (!spr) return true; // never break the layer over a missing sprite
        spr->setScale(0.6f);

        auto btn = CCMenuItemSpriteExtra::create(
            spr, this, menu_selector(ReplacerLevelSelectLayer::onReplacerOpen)
        );
        btn->setID("replace-level-button"_spr);

        auto menu = CCMenu::create();
        menu->setID("replace-level-menu"_spr);
        menu->setPosition({0.f, 0.f});
        btn->setPosition({34.f, 34.f}); // bottom-left; adjust if another mod collides
        menu->addChild(btn);
        this->addChild(menu, 20);

        (void)winSize;
        return true;
    }

    void onReplacerOpen(CCObject*) {
        int page = m_scrollLayer ? m_scrollLayer->m_page : 0;
        int levelID = page + 1;
        if (levelID < kFirstMainLevel || levelID > kLastMainLevel) {
            Notification::create("Swipe to an official level (1-22) first", NotificationIcon::Warning)->show();
            return;
        }
        if (auto p = ReplacePopup::create(levelID, page)) p->show();
    }
};

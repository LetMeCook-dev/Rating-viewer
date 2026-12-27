#include <Geode/Geode.hpp>
#include <Geode/modify/CreatorLayer.hpp>
#include <Geode/modify/DailyLevelNode.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

using namespace geode::prelude;

namespace {
    constexpr auto SERVER = "https://www.boomlings.com/database/";
    constexpr auto SECRET = "Wmfd2893gb7";

    struct TimelyButton {
        char const* nodeID;     // ID given to the button by the Node IDs mod
        char const* settingID;
        int levelID;            // special IDs the server accepts for the current level
        bool hasTimer;          // event levels have no usable timer
    };

    // Same order as GJTimedLevelType: daily, weekly, event
    constexpr std::array<TimelyButton, 3> BUTTONS {{
        { "daily-button",  "show-daily",  -1, true  },
        { "weekly-button", "show-weekly", -2, true  },
        { "event-button",  "show-event",  -3, false },
    }};

    struct Rating {
        int face = 0;           // number used by GJDifficultySprite
        int feature = 0;        // GJFeatureState
        int64_t timelyID = 0;   // number of the daily/weekly, 0 if unknown
        int64_t expires = 0;    // unix time after which we ask the server again

        bool looksLike(Rating const& other) const {
            return face == other.face && feature == other.feature;
        }
    };

    // Kept while the game runs, so reopening the menu doesn't spam the server
    std::array<std::optional<Rating>, 3> s_cache;
    std::array<int64_t, 3> s_retryAt {};

    // The level the game itself showed when the button was opened
    std::array<std::optional<Rating>, 3> s_opened;

    int64_t now() {
        return std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count();
    }

    int64_t toInt(std::string_view str) {
        return utils::numFromString<int64_t>(str).unwrapOr(0);
    }

    Rating makeRating(
        bool demon, int64_t demonDifficulty, bool isAuto,
        int64_t average, int64_t epic, int64_t featured
    ) {
        Rating rating;
        if (demon) {
            switch (demonDifficulty) {
                case 3:  rating.face = 7;  break; // easy demon
                case 4:  rating.face = 8;  break; // medium demon
                case 5:  rating.face = 9;  break; // insane demon
                case 6:  rating.face = 10; break; // extreme demon
                default: rating.face = 6;  break; // hard demon
            }
        }
        else if (isAuto) {
            rating.face = -1;
        }
        else {
            // 1 = easy ... 5 = insane, 0 = N/A
            rating.face = static_cast<int>(std::clamp<int64_t>(average, 0, 5));
        }

        if (epic > 0) {
            rating.feature = static_cast<int>(std::min<int64_t>(epic, 3)) + 1;
        }
        else if (featured > 0) {
            rating.feature = 1;
        }
        return rating;
    }

    // Reads the "key:value:key:value" level data before the first '#'
    std::optional<Rating> parseLevel(std::string_view response) {
        auto level = response.substr(0, response.find('#'));

        std::unordered_map<int64_t, std::string_view> keys;
        while (!level.empty()) {
            auto keyEnd = level.find(':');
            if (keyEnd == std::string_view::npos) break;
            auto key = level.substr(0, keyEnd);
            level.remove_prefix(keyEnd + 1);

            auto valueEnd = level.find(':');
            keys[toInt(key)] = level.substr(0, valueEnd);
            if (valueEnd == std::string_view::npos) break;
            level.remove_prefix(valueEnd + 1);
        }

        auto get = [&](int64_t key) -> int64_t {
            auto it = keys.find(key);
            return it == keys.end() ? 0 : toInt(it->second);
        };

        // No level ID means the server sent an error (like "-1")
        if (get(1) <= 0) return std::nullopt;

        return makeRating(
            get(17) != 0, get(43), get(25) != 0,
            get(8) > 0 ? get(9) / get(8) : 0, get(42), get(19)
        );
    }

    Rating ratingFromLevel(GJGameLevel* level) {
        return makeRating(
            level->m_demon.value() > 0, level->m_demonDifficulty, level->m_autoLevel,
            level->m_ratings > 0 ? level->m_ratingsSum / level->m_ratings : 0,
            level->m_isEpic, level->m_featured
        );
    }

    // What the game will show when the button is opened, if it already knows
    std::optional<Rating> ratingFromGame(size_t type) {
        if (s_opened[type] && s_opened[type]->expires > now()) return s_opened[type];

        auto glm = GameLevelManager::get();
        auto timedType = static_cast<GJTimedLevelType>(type);
        auto activeID = glm->getActiveDailyID(timedType);
        if (activeID <= 0) return std::nullopt;

        auto level = glm->getSavedDailyLevel(activeID);
        if (!level) return std::nullopt;

        // An unfinished level stays on its button, even after a newer one is out.
        // A finished one only counts if it is still the current one.
        bool finished = level->m_normalPercent.value() >= 100;
        if (finished && glm->getDailyID(timedType) != activeID) return std::nullopt;

        return ratingFromLevel(level);
    }

    web::WebRequest makeRequest(std::string const& body) {
        web::WebRequest req;
        // The server rejects requests that have a user agent
        req.userAgent("");
        req.header("Content-Type", "application/x-www-form-urlencoded");
        req.timeout(asp::Duration::fromSecs(60));
        req.bodyString(body);
        return req;
    }

    arc::Future<std::optional<Rating>> fetchRating(size_t type, std::optional<Rating> old) {
        auto const& button = BUTTONS[type];

        int64_t timelyID = 0;
        int64_t secondsLeft = 3600;

        // Small request first: "number|seconds left"
        if (button.hasTimer) {
            auto req = makeRequest(fmt::format("secret={}&type={}", SECRET, type));
            auto res = co_await req.post(std::string(SERVER) + "getGJDailyLevel.php");
            auto text = res.string().unwrapOr("");
            auto split = text.find('|');
            if (res.ok() && split != std::string::npos) {
                auto view = std::string_view(text);
                timelyID = toInt(view.substr(0, split));
                view.remove_prefix(split + 1);
                secondsLeft = toInt(view.substr(0, view.find('|')));
            }
        }
        auto expires = now() + std::clamp<int64_t>(secondsLeft, 60, 6 * 3600);

        // Still the same level, no need to download it again
        if (old && timelyID > 0 && old->timelyID == timelyID) {
            old->expires = expires;
            co_return old;
        }

        auto req = makeRequest(fmt::format(
            "secret={}&levelID={}&gameVersion=22&binaryVersion=47", SECRET, button.levelID
        ));
        auto res = co_await req.post(std::string(SERVER) + "downloadGJLevel22.php");
        if (!res.ok()) {
            log::warn("Could not load {} (HTTP {})", button.nodeID, res.code());
            co_return std::nullopt;
        }

        auto text = res.string().unwrapOr("");
        auto rating = parseLevel(text);
        if (!rating) {
            log::warn("No level for {}: {}", button.nodeID, text.substr(0, 60));
            co_return std::nullopt;
        }
        rating->timelyID = timelyID;
        rating->expires = expires;
        co_return rating;
    }
}

// Remembers exactly which level the game shows, so the face always matches it
class $modify(TimelyLevelNode, DailyLevelNode) {
    bool init(GJGameLevel* level, DailyLevelPage* page, bool isNew) {
        if (!DailyLevelNode::init(level, page, isNew)) return false;

        if (level && page) {
            auto type = static_cast<size_t>(page->m_type);
            if (type < s_opened.size()) {
                auto secondsLeft = GameLevelManager::get()->getDailyTimer(page->m_type);
                auto rating = ratingFromLevel(level);
                rating.expires = now() + std::max(secondsLeft, 3600);
                s_opened[type] = rating;
            }
        }
        return true;
    }
};

class $modify(TimelyCreatorLayer, CreatorLayer) {
    struct Face {
        Ref<CCMenuItemSpriteExtra> button;
        GJDifficultySprite* sprite = nullptr;
        Rating rating;
    };

    struct Fields {
        std::array<Face, 3> m_faces;
        // Cancelled automatically when the menu closes
        async::TaskHolder<std::optional<Rating>> m_task;
    };

    bool init() {
        if (!CreatorLayer::init()) return false;

        for (size_t type = 0; type < BUTTONS.size(); type++) {
            if (!Mod::get()->getSettingValue<bool>(BUTTONS[type].settingID)) continue;
            m_fields->m_faces[type].button = typeinfo_cast<CCMenuItemSpriteExtra*>(
                this->getChildByIDRecursive(BUTTONS[type].nodeID)
            );
        }

        this->refreshRatings(0.f);
        this->schedule(schedule_selector(TimelyCreatorLayer::refreshRatings), .5f);
        this->schedule(schedule_selector(TimelyCreatorLayer::followButtons));
        return true;
    }

    void refreshRatings(float) {
        for (size_t type = 0; type < BUTTONS.size(); type++) {
            if (!m_fields->m_faces[type].button) continue;

            // The game's own level comes first, the server is only asked when needed
            if (auto rating = ratingFromGame(type)) {
                this->showRating(type, *rating);
                continue;
            }

            auto const& cached = s_cache[type];
            if (cached) this->showRating(type, *cached);
            if (!cached || cached->expires <= now()) this->download(type);
        }
    }

    void download(size_t type) {
        // One at a time, the server refuses too many downloads at once
        if (m_fields->m_task.isPending() || s_retryAt[type] > now()) return;

        m_fields->m_task.spawn(
            fetchRating(type, s_cache[type]),
            [this, type](std::optional<Rating> rating) {
                if (rating) s_cache[type] = rating;
                else s_retryAt[type] = now() + 30;
                this->refreshRatings(0.f);
            }
        );
    }

    void showRating(size_t type, Rating const& rating) {
        auto& face = m_fields->m_faces[type];
        if (face.sprite) {
            if (face.rating.looksLike(rating)) return;
            face.sprite->removeFromParent();
            face.sprite = nullptr;
        }

        // The long name tells the demons apart ("Easy Demon", "Hard Demon"...)
        auto sprite = GJDifficultySprite::create(rating.face, GJDifficultyName::Long);
        if (!sprite) return;

        if (Mod::get()->getSettingValue<bool>("show-glow")) {
            sprite->updateFeatureState(static_cast<GJFeatureState>(rating.feature));
        }
        sprite->setID(fmt::format("{}-face"_spr, BUTTONS[type].nodeID));

        // On the menu itself and not inside the button, so the game can't
        // remove or hide it when the button is clicked
        this->addChild(sprite, 1);

        face.sprite = sprite;
        face.rating = rating;
        this->followButtons(0.f);
    }

    // Keeps every face on the top-left corner of its button
    void followButtons(float) {
        auto size = static_cast<float>(Mod::get()->getSettingValue<double>("size"));

        for (auto& face : m_fields->m_faces) {
            if (!face.sprite || !face.button) continue;

            auto image = face.button->getNormalImage();
            if (!image) continue;

            auto imageSize = image->getContentSize();
            auto toLayer = [&](float x, float y) {
                return this->convertToNodeSpace(image->convertToWorldSpace({
                    imageSize.width * x, imageSize.height * y
                }));
            };
            auto width = toLayer(1.f, 0.f).x - toLayer(0.f, 0.f).x;
            auto faceSize = face.sprite->getContentSize();

            face.sprite->setPosition(toLayer(.10f, .84f));
            face.sprite->setScale(
                width * .32f * size / std::max({ faceSize.width, faceSize.height, 1.f })
            );
            face.sprite->setVisible(face.button->isVisible());
        }
    }
};

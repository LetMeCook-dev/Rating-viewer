#include <Geode/Geode.hpp>
#include <Geode/modify/CreatorLayer.hpp>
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
    };

    // Kept while the game runs, so reopening the menu doesn't spam the server
    std::array<std::optional<Rating>, 3> s_cache;
    std::array<int64_t, 3> s_retryAt {};

    int64_t now() {
        return std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count();
    }

    int64_t toInt(std::string_view str) {
        return utils::numFromString<int64_t>(str).unwrapOr(0);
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

        Rating rating;

        if (get(17) != 0) {
            switch (get(43)) {
                case 3:  rating.face = 7;  break; // easy demon
                case 4:  rating.face = 8;  break; // medium demon
                case 5:  rating.face = 9;  break; // insane demon
                case 6:  rating.face = 10; break; // extreme demon
                default: rating.face = 6;  break; // hard demon
            }
        }
        else if (get(25) != 0) {
            rating.face = -1; // auto
        }
        else if (get(8) > 0) {
            // 1 = easy ... 5 = insane, 0 = N/A
            rating.face = static_cast<int>(std::clamp<int64_t>(get(9) / get(8), 0, 5));
        }

        if (auto epic = get(42); epic > 0) {
            rating.feature = static_cast<int>(std::min<int64_t>(epic, 3)) + 1;
        }
        else if (get(19) > 0) {
            rating.feature = 1;
        }
        return rating;
    }

    web::WebRequest makeRequest(std::string const& body) {
        web::WebRequest req;
        // The server rejects requests that have a user agent
        req.userAgent("");
        req.header("Content-Type", "application/x-www-form-urlencoded");
        req.timeout(asp::Duration::fromSecs(20));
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

class $modify(TimelyCreatorLayer, CreatorLayer) {
    struct Fields {
        // Cancelled automatically when the menu closes
        std::array<async::TaskHolder<std::optional<Rating>>, 3> m_tasks;
    };

    bool init() {
        if (!CreatorLayer::init()) return false;

        for (size_t type = 0; type < BUTTONS.size(); type++) {
            if (Mod::get()->getSettingValue<bool>(BUTTONS[type].settingID)) {
                this->loadRating(type);
            }
        }
        return true;
    }

    void loadRating(size_t type) {
        auto const& cached = s_cache[type];
        if (cached && cached->expires > now()) {
            this->showRating(type, *cached);
            return;
        }
        if (s_retryAt[type] > now()) return;

        m_fields->m_tasks[type].spawn(
            fetchRating(type, cached),
            [this, type](std::optional<Rating> rating) {
                if (!rating) {
                    s_retryAt[type] = now() + 60;
                    return;
                }
                s_cache[type] = rating;
                this->showRating(type, *rating);
            }
        );
    }

    void showRating(size_t type, Rating const& rating) {
        auto button = typeinfo_cast<CCMenuItemSpriteExtra*>(
            this->getChildByIDRecursive(BUTTONS[type].nodeID)
        );
        if (!button) return;

        auto image = button->getNormalImage();
        if (!image) return;

        auto face = GJDifficultySprite::create(rating.face, GJDifficultyName::Short);
        if (!face) return;

        // About a third of the button, whatever texture pack is used
        auto buttonSize = image->getContentSize();
        auto faceSize = face->getContentSize();
        auto size = static_cast<float>(Mod::get()->getSettingValue<double>("size"));
        face->setScale(
            buttonSize.width * .32f * size / std::max({ faceSize.width, faceSize.height, 1.f })
        );

        if (Mod::get()->getSettingValue<bool>("show-glow")) {
            face->updateFeatureState(static_cast<GJFeatureState>(rating.feature));
        }

        // Top-left corner of the button
        face->setPosition({ buttonSize.width * .06f, buttonSize.height * .94f });
        face->setZOrder(10);
        face->setID("difficulty-face"_spr);
        image->addChild(face);
    }
};

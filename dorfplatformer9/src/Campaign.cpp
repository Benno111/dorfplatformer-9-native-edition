#include "Campaign.h"
#include "SimulationClock.h"

#include <algorithm>
#include <cmath>
#include <SDL3/SDL.h>

#include <memory>
#include <set>
#include <tuple>
#include <stdexcept>

namespace {
constexpr double invincibilityDuration = 12 * 165879.0 / 48000; // Twelve Jungle loops.
constexpr double tickSeconds = SimulationClock::tickSeconds;
constexpr double clockStep = 0.0513;
constexpr double gameOverSeconds = 760367.0 / 48000;
constexpr double daylightLength = 1320 * clockStep;
constexpr double sunset = 100 * clockStep;
constexpr double nightLength = 840 * clockStep;
constexpr double dayLength = daylightLength + sunset + nightLength;
constexpr double dawnLength = 100 * clockStep;
constexpr double campaignLength = 3 * dayLength + 2 * dawnLength;

bool near(Point a, Point b, double width, double height) {
    return std::abs(a.x - b.x) < width && std::abs(a.y - b.y) < height;
}

bool overlaps(const Box& a, const Box& b, Point offset) {
    return a.right > b.left + offset.x && a.left < b.right + offset.x &&
           a.top > b.bottom + offset.y && a.bottom < b.top + offset.y;
}

double playerHeight(Power power, bool crouched) {
    return power == Power::Small ? 22 : (crouched ? 25 : 43);
}
}

std::istringstream openGameData(const std::filesystem::path& path) {
    std::size_t length = 0;
    const std::unique_ptr<char, decltype(&SDL_free)> content(
        static_cast<char*>(SDL_LoadFile(path.string().c_str(), &length)), SDL_free);
    if (!content) throw std::runtime_error(path.string() + ": " + SDL_GetError());
    return std::istringstream(std::string(content.get(), length));
}

namespace {
bool readRawLevel(const std::string& code, Level& level) {
    std::array<std::string, 4> sections;
    std::istringstream encoded(code);
    for (auto& section : sections) {
        if (!std::getline(encoded, section, '>')) return false;
        std::replace(section.begin(), section.end(), '|', ' ');
    }
    if (!encoded.eof()) return false;
    std::istringstream xs(sections[0]), ys(sections[1]), types(sections[2]), metadata(sections[3]);
    std::string start, end, extra;
    if (!(xs >> start >> level.name) || start != "[code]" ||
        !(metadata >> level.theme >> level.upperTheme >> end) || end != "[/code]" ||
        (metadata >> extra)) return false;

    while (!(xs >> std::ws).eof()) {
        Object object;
        if (!(xs >> object.position.x) || !(ys >> object.position.y) || !(types >> object.type) ||
            level.objects.size() == 100000) return false;
        level.objects.push_back(object);
    }
    return !(ys >> extra) && !(types >> extra);
}

bool readLegacyLevel(const std::string& line, std::istream& input, Level& level) {
    std::istringstream header(line);
    std::string extra;
    std::size_t count = 0;
    if (!(header >> level.name >> level.theme >> level.upperTheme >> count) || (header >> extra) ||
        count > 100000) return false;
    level.objects.resize(count);
    for (auto& object : level.objects) {
        if (!(input >> object.position.x >> object.position.y >> object.type)) return false;
    }
    return true;
}
}

Levels loadLevels(const std::filesystem::path& path) {
    std::istringstream input;
    try {
        input = openGameData(path);
    } catch (const std::runtime_error& error) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Could not load campaign levels: %s", error.what());
        return {};
    }
    input >> std::ws;
    const bool raw = input.peek() == '[' || input.str().find("[code]|") != std::string::npos;
    Levels levels;
    std::string line;
    while (std::getline(input >> std::ws, line)) {
        Level level;
        const auto body = input.tellg();
        if (!(raw ? readRawLevel(line, level) : readLegacyLevel(line, input, level))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Skipping malformed level in %s", path.string().c_str());
            if (!raw && body != std::streampos(-1)) {
                input.clear();
                input.seekg(body);
            }
            continue;
        }
        if (level.theme < 1 || level.theme > 6 || level.upperTheme < 1 || level.upperTheme > 6) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Using default theme for invalid header in %s", level.name.c_str());
            if (level.theme < 1 || level.theme > 6) level.theme = 1;
            if (level.upperTheme < 1 || level.upperTheme > 6) level.upperTheme = 1;
        }
        const auto invalidObject = [](const Object& object) {
            return !std::isfinite(object.position.x) || !std::isfinite(object.position.y) ||
                   object.type < 1 || object.type > 30;
        };
        bool skippedObject = false;
        const auto count = level.objects.size();
        using Placement = std::tuple<double, double, int>;
        const auto placement = [](const Object& object) {
            return Placement{object.position.x, object.position.y, object.type};
        };
        std::set<Placement> pipeDestinations;
        for (std::size_t j = 0; j < count; ++j) {
            if (level.objects[j].type == 16 && !invalidObject(level.objects[j]) && j + 1 < count &&
                level.objects[j + 1].type == 18 && !invalidObject(level.objects[j + 1])) {
                pipeDestinations.insert(placement(level.objects[++j]));
            }
        }
        // Keep the paired destination row even when a loose copy appears earlier.
        std::set<Placement> seen;
        std::set<std::pair<Placement, Placement>> pipePairs;
        std::vector<Object> unique;
        unique.reserve(count);
        for (std::size_t j = 0; j < count; ++j) {
            const auto& object = level.objects[j];
            if (invalidObject(object) || (object.type == 16 &&
                (j + 1 == count || level.objects[j + 1].type != 18 || invalidObject(level.objects[j + 1])))) {
                skippedObject = true;
                continue;
            }
            const auto key = placement(object);
            if (object.type == 16) {
                const auto& destination = level.objects[++j];
                if (pipePairs.emplace(key, placement(destination)).second) {
                    unique.push_back(object);
                    unique.push_back(destination);
                }
            } else if (pipeDestinations.count(key) == 0 && seen.insert(key).second) {
                unique.push_back(object);
            }
        }
        if (skippedObject) SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Ignoring invalid objects or unpaired pipes in %s", level.name.c_str());
        if (unique.empty()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Skipping empty level %s", level.name.c_str());
            continue;
        }
        level.objects = std::move(unique);
        levels.push_back(std::move(level));
    }
    if (levels.size() < 6) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Loaded %zu playable levels from %s", levels.size(), path.string().c_str());
    }
    return levels;
}

int Campaign::day() const {
    if (worldTime < dayLength) return 1;
    if (worldTime < 2 * dayLength + dawnLength) return 2;
    return 3;
}

int Campaign::theme() const {
    return upper == 0 ? level().theme : level().upperTheme;
}

Point Campaign::exitPosition() const {
    const auto& objects = level().objects;
    const auto exit = std::find_if(objects.begin(), objects.end(), [](const Object& object) {
        return object.type == 19;
    });
    return exit == objects.end() ? Point{1500, double(upper)} : exit->position;
}

float Campaign::darkness() const {
    const double start = (day() - 1) * (dayLength + dawnLength);
    const double localTime = worldTime - start;
    if (day() > 1 && localTime < 0) {
        return static_cast<float>(std::clamp(-localTime / dawnLength, 0.0, 1.0));
    }
    return static_cast<float>(std::clamp((localTime - daylightLength) / sunset, 0.0, 1.0));
}

bool Campaign::night() const {
    const double start = (day() - 1) * (dayLength + dawnLength);
    const double localTime = worldTime - start;
    return (day() > 1 && localTime < -dawnLength / 2) || localTime >= daylightLength;
}

float Campaign::clockProgress() const {
    const double localTime = worldTime - (day() - 1) * (dayLength + dawnLength);
    if (localTime < 0) return night() ? 1.0f : 0.0f;
    const double progress = night() ? (localTime - daylightLength - sunset) / nightLength
                                    : localTime / daylightLength;
    return static_cast<float>(std::clamp(progress, 0.0, 1.0));
}

double Campaign::finalNightSeconds() const {
    const double remaining = campaignLength - worldTime;
    if (remaining > nightLength) return -1;
    return std::max(0.0, remaining) / (clockStep * 60);
}

double Campaign::worldFloodHeight() const {
    return -200 + elapsed * (0.7 / clockStep);
}

double Campaign::pipeSpriteY() const {
    if (!pipeSwitched) return player.y - 48 * std::clamp(elapsed / pipeEntrySeconds, 0.0, 1.0);
    const double progress = (elapsed - pipeWarpSeconds) / (pipeExitSeconds - pipeWarpSeconds);
    return player.y - 38 * (1 - std::clamp(progress, 0.0, 1.0));
}

float Campaign::pipeFade() const {
    constexpr double fadeSeconds = pipeWarpSeconds - pipeEntrySeconds;
    const double progress = pipeSwitched ? (pipeWarpSeconds + fadeSeconds - elapsed) / fadeSeconds
                                         : (elapsed - pipeEntrySeconds) / fadeSeconds;
    return static_cast<float>(std::clamp(progress, 0.0, 1.0));
}

double Campaign::clearWalkProgress() const {
    return std::clamp((elapsed - clearHoldSeconds) / (clearExitSeconds - clearHoldSeconds), 0.0, 1.0);
}

void Campaign::changeScene(Scene next) {
    scene = next;
    elapsed = 0;
    if (next != Scene::Play) {
        fireballs.clear();
        fireCooldown = 0;
    }
}

void Campaign::start(int selected) {
    if (levels.empty()) return;
    levelIndex = std::clamp(selected, 0, static_cast<int>(levels.size()) - 1);
    power = Power::Small;
    worldTime = -6;
    specialRemaining = 0;
    paused = false;
    downWasHeld = false;
    jumpWasHeld = false;
    sounds.clear();
    spawn();
    changeScene(Scene::Intro);
}

void Campaign::resetActors() {
    actors.clear();
    for (const auto& object : level().objects) {
        if ((object.type == 15 || object.type == 24) &&
            (object.position.y > 400) == (upper != 0)) {
            actors.push_back({object.position, object.type, -1, 0, 0, object.type == 24 ? 3 : 1});
        }
    }
}

void Campaign::spawn() {
    upper = 0;
    player = {-100, 100};
    velocity = {};
    camera = 0;
    facing = 1;
    grounded = false;
    crouched = false;
    invincible = 0;
    walkFrame = 0;
    jumpHoldTicks = 0;
    playerMovementPhase = 0;
    bounceProtectionTicks = 0;
    dragonPhase = 0;
    dragonHealth = 0;
    dragonGrace = 0;
    dragonTransition = 0;
    dragonDrops = 0;
    meteorDrops = 0;
    meteorCooldown = 0;
    meteors.clear();
    powerBlockContact.assign(level().objects.size(), false);
    resetActors();
}

bool Campaign::blocked(const Box& bounds) const {
    for (const auto& object : level().objects) {
        if (std::abs(object.position.x - (bounds.left + bounds.right) / 2) > 80 ||
            std::abs(object.position.y - bounds.bottom) > 100) continue;
        for (const auto& shape : collision[object.type]) {
            if (overlaps(bounds, shape, object.position)) return true;
        }
    }
    return false;
}

void Campaign::eject(Point& point, Point& speed, double halfWidth, double height,
                     int preferredDirection) const {
    const Box bounds{point.x - halfWidth, point.x + halfWidth, point.y, point.y + height};
    if (!blocked(bounds)) return;

    // Each overlapping tile rules out an interval of entity positions on
    // either axis. Merge the intervals around the entity so a push clears
    // the entire connected obstruction, including adjacent tiles.
    using Interval = std::pair<double, double>;
    std::vector<Interval> horizontal, vertical;
    for (const auto& object : level().objects) {
        const auto [x, y] = object.position;
        for (const auto& shape : collision[object.type]) {
            const Box tile{x + shape.left, x + shape.right, y + shape.bottom, y + shape.top};
            if (bounds.bottom < tile.top && bounds.top > tile.bottom) {
                horizontal.emplace_back(tile.left - halfWidth, tile.right + halfWidth);
            }
            if (bounds.left < tile.right && bounds.right > tile.left) {
                vertical.emplace_back(tile.bottom - height, tile.top);
            }
        }
    }
    const auto escapeInterval = [](std::vector<Interval>& intervals, double origin) {
        std::sort(intervals.begin(), intervals.end());
        if (intervals.empty()) return Interval{origin, origin};
        auto merged = intervals.front();
        for (const auto& interval : intervals) {
            if (interval.first < merged.second) {
                merged.second = std::max(merged.second, interval.second);
                continue;
            }
            if (merged.first < origin && origin < merged.second) return merged;
            if (interval.first >= origin) return Interval{origin, origin};
            merged = interval;
        }
        return merged.first < origin && origin < merged.second ? merged : Interval{origin, origin};
    };

    const auto [left, right] = escapeInterval(horizontal, point.x);
    const auto [down, up] = escapeInterval(vertical, point.y);
    const double horizontalExit = point.x - left == right - point.x
        ? (preferredDirection < 0 ? left : right)
        : (point.x - left < right - point.x ? left : right);
    const double verticalExit = up - point.y <= point.y - down ? up : down;
    if (std::abs(verticalExit - point.y) <= std::abs(horizontalExit - point.x)) {
        point.y = verticalExit;
        speed.y = 0;
    } else {
        point.x = horizontalExit;
        speed.x = 0;
    }
}

void Campaign::move(Point& point, double& speed, bool horizontal, double halfWidth, double height) {
    // Scratch rounds half ties toward positive infinity. Movement still uses the sign of velocity.
    const double distance = horizontal ? std::abs(std::floor(speed + 0.5)) : std::floor(std::abs(speed) + 0.5);
    const double direction = speed < 0 ? -1 : 1;
    const bool playerWalking = horizontal && &point == &player;
    for (int i = 0; i < distance; ++i) {
        Point next = point;
        (horizontal ? next.x : next.y) += direction;
        const bool hitsSolid = blocked({next.x - halfWidth, next.x + halfWidth, next.y, next.y + height});
        // An embedded player can walk through the overlap until fully clear.
        // Checking each step prevents walking back into a wall after exiting.
        if (hitsSolid && !(playerWalking &&
            blocked({point.x - halfWidth, point.x + halfWidth, point.y, point.y + height}))) {
            if (&point == &player && !horizontal && speed < 0) grounded = true;
            speed = 0;
            return;
        }
        point = next;
    }
}

void Campaign::bounce(int protectionTicks) {
    velocity.y = 32;
    grounded = false;
    jumpHoldTicks = 0;
    bounceProtectionTicks = protectionTicks;
    sounds.push_back(Sound::Stomp);
}

bool Campaign::damage() {
    if (invincible > 0 || bounceProtectionTicks > 0 || special()) return false;
    if (power == Power::Small) {
        die();
        return true;
    }
    power = static_cast<Power>(static_cast<int>(power) - 1);
    invincible = 1.34;
    sounds.push_back(Sound::PowerDown);
    return true;
}

void Campaign::die() {
    specialRemaining = 0;
    player.y = std::max(player.y, upper - 175.0);
    velocity = {0, player.y - upper > 100 ? 11.0 : 15.0};
    deathStartY = player.y;
    sounds.push_back(Sound::Death);
    changeScene(Scene::Death);
}

void Campaign::finish(int next) {
    clearNext = next;
    sounds.push_back(Sound::Clear);
    changeScene(Scene::Clear);
}

void Campaign::interact(Controls controls) {
    const auto& objects = level().objects;
    const auto exit = exitPosition();
    const double halfWidth = power == Power::Small ? 5 : 10;
    const Box bodyBounds{player.x - halfWidth, player.x + halfWidth, player.y,
                         player.y + playerHeight(power, crouched)};
    if (!dragonActive() && (exit.y > 400) == (upper != 0) &&
        overlaps(bodyBounds, exitBounds, exit)) {
        finish(levelIndex + 1);
        return;
    }
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto& object = objects[i];
        const int type = object.type;
        if (type != 6 && type != 7 && type != 16) continue;
        if (type == 16) {
            const bool onLip = std::any_of(collision[type].begin(), collision[type].end(),
                [&](const Box& shape) {
                    return bodyBounds.right > object.position.x + shape.left &&
                           bodyBounds.left < object.position.x + shape.right &&
                           std::abs(player.y - (object.position.y + shape.top)) < 1.01;
                });
            if (!onLip || !controls.down || downWasHeld || !grounded ||
                (level().name == "1-6" && day() == 1)) continue;
            pipeExit = objects[i + 1].position;
            pipeSwitched = false;
            player.x = object.position.x;
            sounds.push_back(Sound::Pipe);
            changeScene(Scene::Pipe);
            return;
        }

        const Box reach{bodyBounds.left - 1.01, bodyBounds.right + 1.01,
                        bodyBounds.bottom - 1.01, bodyBounds.top + 1.01};
        const bool touching = std::any_of(collision[type].begin(), collision[type].end(),
            [&](const Box& shape) { return overlaps(reach, shape, object.position); });
        if (!touching) {
            powerBlockContact[i] = false;
            continue;
        }
        if (powerBlockContact[i]) continue;
        if (type == 7) {
            powerBlockContact[i] = damage();
            if (scene == Scene::Death) return;
        } else {
            powerBlockContact[i] = true;
            if (power == Power::Full) {
                if (special()) continue;
                specialRemaining = invincibilityDuration;
            } else {
                power = static_cast<Power>(static_cast<int>(power) + 1);
            }
            sounds.push_back(Sound::PowerUp);
        }
    }
}

void Campaign::killActor(Actor& actor) {
    actor.health = 0;
    sounds.push_back(Sound::Kill);
    if (actor.type == 24) {
        actor.death = ActorDeath::Launch;
        actor.velocityY = 22;
    } else {
        actor.death = ActorDeath::Fire;
        actor.cooldown = 0.5;
    }
}

void Campaign::updateActors() {
    for (auto& actor : actors) {
        if (actor.death == ActorDeath::Launch) {
            actor.velocityY -= 2;
            actor.position.y += actor.velocityY;
        } else {
            actor.cooldown = std::max(0.0, actor.cooldown - tickSeconds);
        }
    }
    const auto removeDefeated = [this](const Actor& actor) {
        if (actor.health > 0) return false;
        if (actor.death == ActorDeath::Launch) return actor.position.y < upper - 250;
        return actor.cooldown == 0;
    };
    actors.erase(std::remove_if(actors.begin(), actors.end(), removeDefeated), actors.end());
    for (auto& actor : actors) {
        if (actor.health <= 0 || std::abs(actor.position.x - camera) > 425) continue;
        const bool guard = actor.type == 24;
        Point motion{guard ? 0.0 : actor.direction * 2.0, actor.velocityY};
        eject(actor.position, motion, 10, 23, -actor.direction);
        actor.velocityY = std::max(-22.0, motion.y - 1.96);
        move(actor.position, actor.velocityY, false, 10, 23);
        if (guard) {
            if (actor.velocityY == 0) actor.velocityY = 13;
        } else {
            double walk = motion.x;
            move(actor.position, walk, true, 10, 23);
            if (walk == 0) actor.direction *= -1;
        }
        if (actor.position.y < upper - 300) {
            actor.health = 0;
            actor.cooldown = 0;
            continue;
        }
        if (!near({player.x, player.y + 10}, {actor.position.x, actor.position.y + 13}, 23, 25)) continue;
        if (special()) {
            killActor(actor);
        } else if (velocity.y < 0) {
            actor.health = 0;
            actor.death = ActorDeath::Stomp;
            actor.cooldown = Actor::stompFadeSeconds;
            bounce(actor.type == 24 ? 14 : 15);
        } else {
            damage();
            if (scene == Scene::Death) return;
        }
    }
}

void Campaign::updateFireballs(bool fire) {
    if (fireCooldown > 0) --fireCooldown;
    if (fire && power == Power::Full && fireCooldown == 0) {
        fireCooldown = 12;
        fireballs.push_back({{player.x, player.y + 22}, {14.0 * facing, 9}, 120});
        sounds.push_back(Sound::Fireball);
    }

    for (auto& ball : fireballs) {
        if (ball.ticksLeft <= 0) continue;
        --ball.ticksLeft;
        move(ball.position, ball.velocity.x, true, 4, 8);
        if (ball.velocity.x == 0 || std::abs(ball.position.x - camera) > 320 ||
            ball.position.y < upper - 180 || ball.position.y > upper + 180) {
            ball.ticksLeft = 0;
            continue;
        }
        ball.velocity.y -= 2;
        const bool falling = ball.velocity.y < 0;
        move(ball.position, ball.velocity.y, false, 4, 8);
        if (falling && ball.velocity.y == 0) ball.velocity.y = 13;

        for (auto& actor : actors) {
            if (actor.health <= 0 || !near(ball.position, {actor.position.x, actor.position.y + 12}, 18, 22)) continue;
            killActor(actor);
            ball.ticksLeft = 0;
            break;
        }
    }
    fireballs.erase(std::remove_if(fireballs.begin(), fireballs.end(),
                                   [](const Fireball& ball) { return ball.ticksLeft <= 0; }),
                    fireballs.end());
}

void Campaign::updateDragon() {
    if (level().name != "1-6") return;
    if (dragonPhase == 0 && player.x > 9200) {
        dragonPhase = 1;
        dragonHealth = 3;
        dragonDirection = 1;
        dragon = {9295, upper + 41.0};
        power = Power::Full;
        sounds.push_back(Sound::Dragon);
    }
    if (!dragonActive()) return;
    camera = 9200;
    player.x = std::clamp(player.x, camera - 222, camera + 222);
    if (dragonTransition > 0) {
        dragonTransition = std::max(0.0, dragonTransition - tickSeconds);
        return;
    }

    dragonGrace = std::max(0.0, dragonGrace - tickSeconds);
    if (dragonPhase < 3) {
        dragon.x += dragonDirection;
        if (dragon.x >= 9403 || dragon.x <= 9245) dragonDirection *= -1;
        for (auto& ball : fireballs) {
            if (ball.ticksLeft <= 0 || !near(ball.position, dragon, 88, 70)) continue;
            const bool movingRight = dragonDirection > 0;
            dragonHealth -= dragonPhase == 1 ? (movingRight ? 0.10 : 0.30)
                                             : (movingRight ? 0.01 : 0.05);
            ball.ticksLeft = 0;
            sounds.push_back(Sound::DragonHit);
        }
        if (near({player.x, player.y + 15}, dragon, 76, 63)) {
            if (special()) dragonHealth = 0;
            else damage();
        }
    } else {
        const Box next{dragon.x - 15, dragon.x + 15, dragon.y - 17, dragon.y + 13};
        // The original falling phase passes through the ceiling before terrain contact starts.
        const bool hitsTerrain = dragon.y < upper + 170 && blocked(next);
        if (!hitsTerrain) dragon.y -= 3;
        const bool touch = near({player.x, player.y + 15}, dragon, 31, 34);
        const bool stomp = player.y > dragon.y + 3 && velocity.y < 0;
        if (touch && dragonGrace == 0 && (stomp || special())) {
            dragonHealth -= special() ? 3 : 1;
            bounce(15);
            dragonGrace = 0.25;
        } else if (touch && dragonGrace == 0 && invincible == 0 && bounceProtectionTicks == 0) {
            dragonHealth -= 1;
            damage();
            dragonGrace = 0.75;
        }
        if (dragon.y < upper - 180 || touch || hitsTerrain) {
            // Cycle across the arena so falls are reproducible across render rates.
            constexpr int dropOffsets[] = {95, -90, 155, -150, 25};
            dragon = {camera + dropOffsets[dragonDrops++ % 5], upper + 250.0};
        }
    }
    if (dragonHealth >= 1 || scene != Scene::Play) return;
    ++dragonPhase;
    if (dragonPhase == 4) {
        sounds.push_back(Sound::DragonDefeated);
    } else if (dragonPhase == 2) {
        dragonHealth = 3;
        dragonTransition = 1;
        dragonDirection = 1;
    } else {
        dragonHealth = 5;
        dragon = {9295, upper + 250.0};
    }
}

void Campaign::updateMeteors() {
    if (dragonPhase != 3) {
        meteors.clear();
        return;
    }
    if (meteorCooldown > 0) --meteorCooldown;
    if (meteorCooldown == 0) {
        constexpr int offsets[] = {-158, 40, 174, -47, 111, -110};
        meteors.push_back({9200.0 + offsets[meteorDrops++ % 6], upper + 220.0});
        meteorCooldown = 42;
    }
    constexpr double radius = 9;
    const Point body{player.x, player.y + playerHeight(power, crouched) / 2};
    meteors.erase(std::remove_if(meteors.begin(), meteors.end(), [&](Point& meteor) {
        meteor.y -= 4;
        if (near(body, meteor, radius + 9, radius + playerHeight(power, crouched) / 2)) {
            damage();
            return true;
        }
        return meteor.y < upper - 180 ||
               (meteor.y < upper + 170 &&
                blocked({meteor.x - radius, meteor.x + radius, meteor.y - radius, meteor.y + radius}));
    }), meteors.end());
}

void Campaign::updatePlayer(Controls controls) {
    // The original applies the held jump from the previous tick before reading
    // movement for this tick. A press starts its hold on downward contact.
    if (jumpHoldTicks > 0 && jumpWasHeld && jumpHoldTicks < 8) {
        velocity.y = 14 / 0.77;
        ++jumpHoldTicks;
    }
    if (!jumpWasHeld) jumpHoldTicks = 0;
    const int currentTheme = theme();
    const bool wantsCrouch = controls.down && power != Power::Small && currentTheme != 4;
    const double width = power == Power::Small ? 5.0 : 10.0;
    const double standingHeight = playerHeight(power, false);
    const double crouchHeight = playerHeight(power, true);
    const bool needsClearance = power != Power::Small && currentTheme != 4 &&
        blocked({player.x - width, player.x + width, player.y, player.y + standingHeight}) &&
        !blocked({player.x - width, player.x + width, player.y, player.y + crouchHeight});
    crouched = wantsCrouch || needsClearance;
    if (wantsCrouch) controls.move = 0;
    if (crouched) controls.jump = false;
    jumpWasHeld = controls.jump;
    const double height = crouched ? crouchHeight : standingHeight;

    if (player.x < -240) {
        player.x = -220;
        velocity.x = 18;
    }
    velocity.y -= backdropIndex() == 3 ? 1.0 : 1.96;
    if (currentTheme == 4) velocity.y = controls.jump ? 4 : std::max(-4.0, velocity.y);
    const bool rising = velocity.y > 0;
    grounded = false;
    move(player, velocity.y, false, width, height);
    if (grounded) {
        jumpHoldTicks = controls.jump && currentTheme != 4 ? 1 : 0;
        if (jumpHoldTicks != 0) sounds.push_back(Sound::Jump);
    } else if (rising && velocity.y == 0) {
        jumpHoldTicks = 0;
    }
    velocity.x = (velocity.x / 2.5 + 2 * controls.move) * 2;
    if (controls.move != 0) facing = controls.move < 0 ? -1 : 1;
    move(player, velocity.x, true, width, height);
    const double motion = std::abs(std::round(velocity.x));
    walkFrame = motion == 0 ? 0 : std::fmod(walkFrame + motion / 6, 5.0);
}

void Campaign::tick(Controls controls) {
    if (paused || scene == Scene::Title) return;
    elapsed += tickSeconds;
    switch (scene) {
    case Scene::Title: return;
    case Scene::Intro:
        if (elapsed >= 1.2) changeScene(Scene::Play);
        return;
    case Scene::Pipe:
        if (!pipeSwitched && elapsed >= pipeWarpSeconds) {
            if (pipeExit.x > 1e15) {
                const auto final = std::find_if(levels.begin() + levelIndex + 1, levels.end(),
                    [](const Level& level) { return level.name == "1-6"; });
                if (final != levels.end()) {
                    worldTime = 2 * dayLength + dawnLength;
                    finish(static_cast<int>(final - levels.begin()));
                } else {
                    finish(levelIndex + 1);
                }
                return;
            }
            pipeSwitched = true;
            upper = pipeExit.y > 400 ? 1100 : 0;
            double lip = 0;
            for (const auto& shape : collision[18]) {
                if (shape.left <= 0 && shape.right >= 0) lip = std::max(lip, shape.top);
            }
            player = {pipeExit.x, pipeExit.y + (lip > 0 ? lip : 24)};
            velocity = {};
            crouched = false;
            camera = std::max(0.0, player.x);
            grounded = false;
            jumpHoldTicks = 0;
            playerMovementPhase = 0;
            bounceProtectionTicks = 0;
            resetActors();
            std::fill(powerBlockContact.begin(), powerBlockContact.end(), false);
        }
        if (elapsed >= pipeExitSeconds) {
            downWasHeld = controls.down;
            changeScene(Scene::Play);
        }
        return;
    case Scene::Death:
        if (player.y >= upper - 210) {
            // Evaluate the original death arc at the current simulation time.
            const double steps = elapsed / clockStep;
            player.y = deathStartY + steps * (velocity.y - (steps + 1) / 2);
        }
        if (elapsed >= worldEchoSeconds && player.y < upper - 210) {
            power = Power::Big;
            specialRemaining = 0;
            spawn();
            changeScene(Scene::Play);
        }
        return;
    case Scene::Clear:
        if (elapsed < (clearNext >= static_cast<int>(levels.size()) ? clearHoldSeconds : clearExitSeconds)) return;
        if (level().name == "1-4" && special()) worldTime = -6;
        specialRemaining = 0;
        if (clearNext >= static_cast<int>(levels.size())) {
            changeScene(Scene::Ending);
        } else {
            levelIndex = clearNext;
            spawn();
            changeScene(Scene::Play);
        }
        return;
    case Scene::Ending:
        if (elapsed >= endingFadeSeconds + 1) changeScene(Scene::Title);
        return;
    case Scene::WorldEnding:
        if (playerMovementPhase == 0) updatePlayer(controls);
        playerMovementPhase ^= 1;
        if (!dragonActive()) camera = std::max(0.0, player.x);
        if (worldFloodHeight() >= player.y - upper) {
            sounds.push_back(Sound::WorldHit);
            changeScene(Scene::Expired);
        }
        return;
    case Scene::Expired:
        if (elapsed >= worldEchoSeconds + gameOverSeconds + 5) changeScene(Scene::Title);
        else if (elapsed >= worldEchoSeconds && elapsed - tickSeconds < worldEchoSeconds) {
            sounds.push_back(Sound::GameOver);
        }
        return;
    case Scene::Play:
        break;
    }

    if (special()) specialRemaining = std::max(0.0, specialRemaining - tickSeconds);
    else {
        const int previousDay = day();
        worldTime += tickSeconds;
        if (day() != previousDay) sounds.push_back(Sound::NewDay);
    }
    if (worldTime >= campaignLength) {
        changeScene(Scene::WorldEnding);
        return;
    }
    invincible = std::max(0.0, invincible - tickSeconds);
    if (bounceProtectionTicks > 0) --bounceProtectionTicks;
    // Run movement at 30 Hz to preserve the per-step jump arc at a slower pace.
    // Contact protection and campaign timers still use the 60 Hz simulation clock.
    if (playerMovementPhase == 0) updatePlayer(controls);
    playerMovementPhase = (playerMovementPhase + 1) % (SimulationClock::ticksPerSecond / 30);
    if (player.y - upper < -300) {
        die();
        return;
    }

    camera = std::max(0.0, player.x);
    updateFireballs(controls.fire);
    updateDragon();
    if (scene != Scene::Play) return;
    updateMeteors();
    if (scene != Scene::Play) return;
    updateActors();
    if (scene != Scene::Play) return;
    interact(controls);
    downWasHeld = controls.down;
}

bool checkCampaign(const Levels& levels) {
    if (levels.size() != 6) return false;
    const auto simulate = [&](unsigned fps) {
        Campaign sample(levels);
        sample.start();
        sample.scene = Scene::Play;
        sample.collision[29].push_back({-18, 18, -18, 18});
        SimulationClock clock;
        std::uint64_t previous = 0;
        unsigned totalTicks = 0;
        for (unsigned frame = 1; frame <= 2 * fps; ++frame) {
            const auto now = frame * SimulationClock::nanosecondsPerSecond / fps;
            const auto ticks = clock.advance(now - previous);
            previous = now;
            for (unsigned tick = 0; tick < ticks; ++tick) {
                sample.tick({totalTicks < 30 ? 0.0f : 1.0f, totalTicks >= 30 && totalTicks < 42, false});
                ++totalTicks;
            }
        }
        return std::array<double, 5>{double(totalTicks), sample.player.x, sample.player.y,
                                      sample.worldTime, sample.elapsed};
    };
    const auto baseline = simulate(60);
    if (baseline[0] != 120 || baseline[1] <= -100) return false;
    for (const auto fps : {15u, 30u, 75u, 120u, 144u, 240u}) {
        if (simulate(fps) != baseline) return false;
    }

    Levels movementLevels = levels;
    movementLevels[0].objects = {{{40, 0}, 15}, {{0, 12}, 7}};
    Campaign movement(movementLevels);
    movement.collision[7] = {{-18, 18, -18, 18}};
    movement.start();
    movement.power = Power::Full;
    movement.scene = Scene::Play;
    movement.player = {40, 8};
    movement.velocity.y = -2;
    movement.tick({});
    if (movement.velocity.y != 32 || movement.actors.front().health != 0 ||
        movement.actors.front().death != ActorDeath::Stomp || movement.actors.front().cooldown != Actor::stompFadeSeconds) return false;
    for (int tick = 1; tick <= 15; ++tick) {
        movement.player = {0, 0};
        movement.velocity = {};
        movement.tick({});
        const auto expectedPower = tick < 15 ? Power::Full : Power::Big;
        if (movement.power != expectedPower) return false;
    }

    for (int tick = 0; tick < 5; ++tick) movement.tick({});
    if (!movement.actors.empty()) return false;

    movementLevels[0].objects = {{{40, 0}, 15}, {{53, 0}, 24}};
    Campaign specialKill(movementLevels);
    specialKill.start();
    specialKill.scene = Scene::Play;
    specialKill.player = {43, 8};
    specialKill.specialRemaining = 1;
    specialKill.tick({});
    if (specialKill.actors[0].death != ActorDeath::Fire ||
        specialKill.actors[1].death != ActorDeath::Launch || specialKill.velocity.y >= 0 ||
        std::count(specialKill.sounds.begin(), specialKill.sounds.end(), Sound::Kill) != 2) return false;
    const auto guardY = specialKill.actors[1].position.y;
    specialKill.tick({});
    if (specialKill.actors.size() != 2 || specialKill.actors[0].cooldown <= 0 ||
        specialKill.actors[1].position.y <= guardY) return false;
    for (int tick = 0; tick < 32; ++tick) specialKill.tick({});
    if (!specialKill.actors.empty()) return false;

    Campaign projectileKill(movementLevels);
    projectileKill.start();
    projectileKill.scene = Scene::Play;
    projectileKill.player = {-100, 0};
    projectileKill.fireballs.push_back({{28, 12}, {12, 2}, 10});
    projectileKill.tick({});
    if (projectileKill.actors[0].death != ActorDeath::Fire || !projectileKill.fireballs.empty() ||
        std::count(projectileKill.sounds.begin(), projectileKill.sounds.end(), Sound::Kill) != 1) return false;

    movementLevels[0].objects = {{{0, -18}, 29}};
    const auto jumpHeight = [&](bool holdJump) {
        Campaign jumper(movementLevels);
        jumper.collision[29].push_back({-18, 18, -18, 18});
        jumper.start();
        jumper.scene = Scene::Play;
        jumper.player = {0, 0};
        double apex = 0;
        for (int tick = 0; tick < 60; ++tick) {
            jumper.tick({0, holdJump || tick == 0, false});
            apex = std::max(apex, jumper.player.y);
        }
        return apex;
    };
    movementLevels[0].objects.clear();
    Campaign walking(movementLevels);
    walking.start();
    walking.scene = Scene::Play;
    walking.tick({1, false, false});
    const double firstX = walking.player.x;
    walking.tick({1, false, false});
    if (firstX != -96 || walking.player.x != firstX) return false;
    walking.tick({1, false, false});
    if (walking.player.x != -89) return false;
    movementLevels[0].objects = {{{0, -18}, 29}};

    if (jumpHeight(false) != 74 || jumpHeight(true) != 170) return false;

    Campaign game(levels);
    Campaign travel(levels);
    travel.collision[16].push_back({-33, 33, -18, 18});
    int pipes = 0;
    for (int index = 0; index < 6; ++index) {
        const auto& objects = levels[index].objects;
        std::set<std::tuple<double, double, int>> placements;
        for (const auto& object : objects) {
            if (object.type != 16 && object.type != 18 &&
                !placements.emplace(object.position.x, object.position.y, object.type).second) return false;
        }
        const auto goal = std::find_if(objects.begin(), objects.end(), [](const Object& object) {
            return object.type == 19;
        });
        if (goal == objects.end()) return false;
        for (std::size_t i = 0; i < objects.size(); ++i) {
            if (objects[i].type == 16) {
                if (i + 1 >= objects.size() || objects[i + 1].type != 18) return false;
                ++pipes;
                travel.start(index);
                travel.scene = Scene::Play;
                const auto entrance = objects[i].position;
                const auto destination = objects[i + 1].position;
                travel.player = {entrance.x, entrance.y + 18};
                travel.upper = entrance.y > 400 ? 1100 : 0;
                travel.dragonPhase = 4;
                if (index == 5) {
                    travel.tick({0, false, true});
                    if (travel.scene != Scene::Play) return false;
                    travel.tick({});
                    travel.worldTime = dayLength;
                }
                travel.tick({0, false, true});
                if (travel.scene != Scene::Pipe) return false;
                for (int frame = 0; frame < (destination.x > 1e15 ? 74 : 120); ++frame) travel.tick({});
                if (destination.x > 1e15) {
                    if (travel.scene != Scene::Clear || travel.day() != 3) return false;
                    for (int frame = 0; frame < 185; ++frame) travel.tick({});
                    if (travel.levelIndex != 5) return false;
                } else if (travel.scene != Scene::Play || travel.player.x != destination.x ||
                           travel.upper != (destination.y > 400 ? 1100 : 0)) {
                    return false;
                }
                if (index == 3 && entrance.y < 400 && destination.x < 0 && destination.y > 400) {
                    if (travel.theme() != 4) return false;
                    const auto before = travel.actors;
                    travel.tick({});
                    if (before.size() != travel.actors.size()) return false;
                    bool walked = false, jumped = false;
                    for (std::size_t actor = 0; actor < before.size(); ++actor) {
                        const auto& now = travel.actors[actor];
                        walked |= now.type == 15 && now.position.x != before[actor].position.x;
                        jumped |= now.type == 24 && now.position.y != before[actor].position.y;
                    }
                    if (!walked || !jumped) return false;
                }
            }
        }
        game.start(index);
        game.scene = Scene::Play;
        game.player = {goal->position.x, goal->position.y + 250};
        game.upper = goal->position.y > 400 ? 1100 : 0;
        if (index == 5) game.dragonPhase = 4;
        game.tick({});
        if (game.scene != Scene::Play) return false;
        game.upper = game.upper == 0 ? 1100 : 0;
        if (game.upper == 0) {
            game.player = {goal->position.x, goal->position.y + 65};
            game.tick({});
            if (game.scene != Scene::Play) return false;
        }
        game.player = {goal->position.x, goal->position.y + 65};
        game.upper = goal->position.y > 400 ? 1100 : 0;
        if (index == 5) game.dragonPhase = 4;
        game.tick({});
        if (game.scene != Scene::Clear) return false;
        for (int frame = 0; frame < 185; ++frame) game.tick({});
        if (index < 5 && game.levelIndex != index + 1) return false;
        if (index == 5 && game.scene != Scene::Ending) return false;
    }
    if (pipes != 20) return false;
    game.start(3);
    game.scene = Scene::Play;
    game.specialRemaining = invincibilityDuration;
    game.worldTime = 70;
    for (const auto& object : game.level().objects) {
        if (object.type == 19) game.player = {object.position.x, object.position.y + 65};
    }
    game.tick({});
    if (game.scene != Scene::Clear) return false;
    for (int frame = 0; frame < 185; ++frame) game.tick({});
    if (game.levelIndex != 4 || game.special() || game.worldTime >= 0) return false;

    Levels guardLevels = levels;
    guardLevels[0].objects = {{{0, -18}, 29}, {{0, 0}, 24}, {{0, 0}, 25}};
    Campaign guardTest(guardLevels);
    guardTest.collision[29].push_back({-18, 18, -18, 18});
    guardTest.start();
    guardTest.scene = Scene::Play;
    for (int i = 0; i < 3; ++i) guardTest.tick({});
    if (guardTest.actors.size() != 1 || guardTest.actors.front().position.x != 0 ||
        guardTest.actors.front().position.y <= 0) return false;

    Levels ejectionLevels = levels;
    ejectionLevels[0].objects = {{{0, 0}, 29}, {{36, 0}, 29}, {{36, 0}, 15}};
    Campaign ejection(ejectionLevels);
    ejection.collision[29].push_back({-18, 18, -18, 18});
    ejection.start();
    ejection.power = Power::Full;
    ejection.scene = Scene::Play;
    ejection.player = {2, 0};
    ejection.tick({});
    if (ejection.player.x != 2 || ejection.player.y != 0 || ejection.actors.front().position.y != 18) return false;

    ejectionLevels[0].objects = {{{0, 0}, 29}, {{36, 0}, 29}};
    ejection.collision[29] = {{-18, 18, -60, 60}};
    ejection.start();
    ejection.power = Power::Full;
    ejection.scene = Scene::Play;
    ejection.player = {18, 0};
    ejection.tick({});
    if (ejection.player.x != 18 || ejection.player.y != 0) return false;
    ejection.tick({1, false, false});
    ejection.tick({1, false, false});
    if (ejection.player.x != 22 || ejection.player.y != 0) return false;
    for (int i = 0; i < 12; ++i) ejection.tick({1, false, false});
    if (ejection.player.x < 64) return false;
    ejection.player = {64, 0};
    ejection.velocity = {};
    for (int i = 0; i < 4; ++i) ejection.tick({-1, false, false});
    if (ejection.player.x != 64) return false;

    ejectionLevels[0].objects = {{{0, -18}, 29}, {{0, 48}, 29}};
    ejection.collision[29] = {{-18, 18, -18, 18}};
    ejection.start();
    ejection.power = Power::Full;
    ejection.scene = Scene::Play;
    ejection.player = {0, 0};
    ejection.tick({1, false, false});
    if (!ejection.crouched || ejection.player.x != 4 || ejection.player.y != 0) return false;

    Levels poweredLevels = levels;
    poweredLevels[0].objects = {{{0, 12}, 6}, {{100, 12}, 7}};
    Campaign powered(poweredLevels);
    powered.collision[6] = powered.collision[7] = {{-18, 18, -18, 18}};
    powered.start();
    powered.power = Power::Full;
    powered.scene = Scene::Play;
    powered.player = {0, 0};
    powered.tick({});
    if (!powered.special() || powered.specialRemaining != invincibilityDuration ||
        powered.power != Power::Full) return false;
    const double frozenTime = powered.worldTime;
    powered.specialRemaining = tickSeconds;
    powered.player = {200, 0};
    powered.tick({});
    powered.player = {100, 0};
    powered.velocity = {};
    powered.tick({});
    if (powered.special() || powered.worldTime <= frozenTime || powered.power != Power::Big) return false;
    powered.player = {0, 0};
    powered.tick({});
    if (powered.power != Power::Full || powered.special()) return false;
    powered.tick({});
    if (powered.special()) return false;
    powered.player = {200, 0};
    powered.tick({});
    powered.player = {0, 0};
    powered.tick({});
    if (!powered.special()) return false;

    Levels projectileLevels = levels;
    projectileLevels[0].objects = {{{58, 16}, 15}};
    Campaign shooting(projectileLevels);
    shooting.start();
    shooting.scene = Scene::Play;
    shooting.player = {0, 0};
    shooting.power = Power::Big;
    shooting.tick({0, false, false, true});
    if (!shooting.fireballs.empty()) return false;
    shooting.power = Power::Full;
    shooting.tick({0, false, false, true});
    if (shooting.fireballs.size() != 1 || shooting.fireballs.front().position.x != 14) return false;
    for (int i = 0; i < 4; ++i) shooting.tick({});
    if (shooting.actors.front().health != 0 || !shooting.fireballs.empty()) return false;

    game.start(5);
    game.scene = Scene::Play;
    game.player = {9201, 120};
    game.tick({});
    if (!game.dragonActive() || game.dragonPhase != 1 || game.camera != 9200 ||
        game.dragon.x != 9296 || game.dragon.y != 41) return false;
    for (int phase = 1; phase <= 2; ++phase) {
        game.dragonTransition = 0;
        game.dragonHealth = 1;
        game.player = {9200, 5};
        game.fireballs.push_back({game.dragon, {14, 0}, 12});
        game.tick({});
        if (game.dragonPhase != phase + 1) return false;
    }
    if (game.dragon.y != 250 || game.dragonHealth != 5 || game.meteors.size() != 1) return false;
    game.meteors.push_back({9200, 39});
    game.player = {9200, 12};
    game.velocity = {};
    game.tick({});
    if (game.power != Power::Big || game.meteors.size() != 1) return false;
    game.dragonHealth = 1;
    game.dragon = {9295, 41};
    game.player = {9295, 41};
    game.velocity = {};
    game.specialRemaining = invincibilityDuration;
    game.tick({});
    if (game.dragonPhase != 4 || !game.meteors.empty()) return false;
    Campaign loaded(levels);
    loaded.start();
    loaded.scene = Scene::Play;
    loaded.player.y = -301;
    loaded.tick({});
    if (loaded.scene != Scene::Death) return false;
    const double deathStart = loaded.player.y;
    for (int tick = 0; tick < 4; ++tick) {
        const double previousY = loaded.player.y;
        loaded.tick({});
        if (loaded.player.y <= previousY) return false;
    }
    if (loaded.player.y - deathStart < 14 || loaded.player.y - deathStart > 19) return false;
    for (int frame = 0; frame < 340; ++frame) loaded.tick({});
    if (loaded.scene != Scene::Death) return false;
    for (int frame = 340; frame < 520; ++frame) loaded.tick({});
    if (loaded.scene != Scene::Play || loaded.levelIndex != 0 || loaded.power != Power::Big) return false;
    loaded.start();
    loaded.scene = Scene::Play;
    if (loaded.power != Power::Small || loaded.levelIndex != 0 || loaded.day() != 1 ||
        loaded.night() || loaded.darkness() != 0 || loaded.clockProgress() != 0) return false;
    for (int day = 1; day <= 3; ++day) {
        const double start = (day - 1) * (dayLength + dawnLength);
        if (day > 1) {
            loaded.worldTime = start - 0.75 * dawnLength;
            if (loaded.day() != day || !loaded.night() || loaded.clockProgress() != 1 ||
                std::abs(loaded.darkness() - 0.75f) > 0.001f) return false;
            loaded.worldTime = start - 0.25 * dawnLength;
            if (loaded.night() || loaded.clockProgress() != 0 ||
                std::abs(loaded.darkness() - 0.25f) > 0.001f) return false;
        }
        loaded.worldTime = start + daylightLength / 2;
        if (loaded.day() != day || loaded.night() ||
            std::abs(loaded.clockProgress() - 0.5f) > 0.001f) return false;
        loaded.worldTime = start + daylightLength + sunset / 2;
        if (!loaded.night() || loaded.clockProgress() != 0 ||
            std::abs(loaded.darkness() - 0.5f) > 0.001f) return false;
        loaded.worldTime = start + daylightLength + sunset + nightLength / 2;
        if (!loaded.night() || loaded.darkness() != 1 ||
            std::abs(loaded.clockProgress() - 0.5f) > 0.001f ||
            (loaded.finalNightSeconds() > 0) != (day == 3)) return false;
    }
    loaded.worldTime = dayLength - tickSeconds / 2;
    loaded.sounds.clear();
    loaded.paused = true;
    loaded.tick({});
    if (loaded.day() != 1 || !loaded.sounds.empty()) return false;
    loaded.paused = false;
    loaded.tick({});
    if (loaded.day() != 2 || loaded.sounds.empty() || loaded.sounds.front() != Sound::NewDay) return false;
    loaded.worldTime = campaignLength;
    loaded.tick({});
    if (loaded.scene != Scene::WorldEnding || loaded.worldFloodHeight() != -200) return false;
    loaded.player.y = -201;
    loaded.tick({});
    if (loaded.scene != Scene::Expired) return false;
    for (int frame = 0; frame < 1800; ++frame) loaded.tick({});
    if (loaded.scene != Scene::Title) return false;
    game.scene = Scene::Ending;
    game.elapsed = 0;
    for (int frame = 0; frame < 720; ++frame) game.tick({});
    return game.scene == Scene::Title;
}

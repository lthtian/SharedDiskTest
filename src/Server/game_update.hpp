#pragma once
#include "game_release.hpp"
#include "lru_cache.h"
#include <functional>

using GameUpdateCb = std::function<std::string(const std::string&, HANDLE)>;

GameUpdateCb makeGameUpdater(sockaddr_in center, game::fs::path gameRoot, game::fs::path stateRoot,
                             std::shared_ptr<LRUCache> cache);

#include "infra/containers/skip_list.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <span>
#include <utility>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(
    const std::uint8_t* data, std::size_t size) {
    infra::containers::SkipList<std::uint32_t, std::uint32_t> list;
    std::map<std::uint32_t, std::uint32_t> model;

    const std::size_t operations = (std::min)(size / 4, std::size_t{2048});
    for (std::size_t i = 0; i < operations; ++i) {
        const auto* op = data + i * 4;
        const std::uint32_t key =
            static_cast<std::uint32_t>(op[1]) |
            (static_cast<std::uint32_t>(op[2]) << 8);
        const std::uint32_t value =
            static_cast<std::uint32_t>(op[2]) |
            (static_cast<std::uint32_t>(op[3]) << 8);

        switch (op[0] % 5) {
        case 0: {
            const bool expected = model.emplace(key, value).second;
            if (list.Insert(key, value) != expected) std::abort();
            break;
        }
        case 1: {
            const auto expected = model.find(key);
            const auto actual = list.Find(key);
            const bool expected_found = expected != model.end();
            if (actual.has_value() != expected_found) std::abort();
            if (expected_found && *actual != expected->second) std::abort();
            break;
        }
        case 2: {
            const bool expected = model.erase(key) != 0;
            if (list.Erase(key) != expected) std::abort();
            break;
        }
        case 3:
            model.clear();
            list.Clear();
            break;
        case 4: {
            const auto snapshot = list.Snapshot();
            if (snapshot.size() != model.size()) std::abort();
            auto expected = model.begin();
            for (const auto& entry : snapshot) {
                if (expected == model.end() ||
                    entry.first != expected->first ||
                    entry.second != expected->second) std::abort();
                ++expected;
            }
            break;
        }
        }

        if (list.Size() != model.size()) std::abort();
        if (list.Empty() != model.empty()) std::abort();
    }

    const auto snapshot = list.Snapshot();
    if (snapshot.size() != model.size()) std::abort();
    auto expected = model.begin();
    for (const auto& entry : snapshot) {
        if (expected == model.end() ||
            entry.first != expected->first ||
            entry.second != expected->second) std::abort();
        ++expected;
    }
    return 0;
}

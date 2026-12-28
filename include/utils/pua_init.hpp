#pragma once

#include "config/config_readable_iface.h"
#include "usage_analytics/system_info.h"
#include "usage_analytics/usage_analytics.h"

#include <duckdb/common/constants.hpp>
#include <duckdb/common/types/uuid.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/storage/object_cache.hpp>

#include <algorithm>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace duckdb {

// Reads the product-usage-analytics extension options from the DuckDB config and
// exposes them through the generic analytics configuration interface. The values
// are read from the ClientContext so that session-level SET statements (executed
// before the first event) are honored.
class DuckDBPuaConfig final : public ::config::IConfigReadable {
public:
    explicit DuckDBPuaConfig(const ClientContext& context) {
        auto setting = [&](const char* name) {
            Value value;
            context.TryGetCurrentSetting(name, value);
            return value.ToString();
        };

        ::config::section_type section;
        section.put("path", setting("graphar_pua_sink_jsonl_file_path"));
        section.put("rotation_size_bytes", setting("graphar_pua_sink_jsonl_file_rotation_size_bytes"));
        section.put("rotation_interval_seconds", setting("graphar_pua_sink_jsonl_file_rotation_interval_seconds"));
        config_.put_child("pua_sink_jsonl_file", std::move(section));
    }

    const ::config::section_type& GetSection(const std::string& section_name) const override {
        if (section_name.empty()) {
            return config_;
        }
        if (const auto section = config_.get_child_optional(section_name)) {
            return section.get();
        }
        static const ::config::section_type empty_section;
        return empty_section;
    }

    std::string GetParameter(const std::string& section_name, const std::string& parameter_name,
                             const std::string& default_value) const override {
        const std::string path = section_name.empty() ? parameter_name : section_name + "." + parameter_name;
        return config_.get<std::string>(path, default_value);
    }

private:
    ::config::config_tree_type config_;
};

namespace usage_analytics {

struct AnalyticsTracker {
    explicit AnalyticsTracker(const DuckDBPuaConfig& config) : config(config) {}

    void Initialize() {
        std::call_once(initialized, [&] {
            auto value = std::make_unique<analytics::usage_analytics::Tracker>();
            value->register_sinks_from(analytics::usage_analytics::Tracker::GetInstance());
            value->set_module("duckdb_graphar");
            value->init(std::cref(config));
            if (!value->find_sink("jsonl_file")) value->disable();
            tracker = std::move(value);
        });
    }

    const DuckDBPuaConfig config;
    std::once_flag initialized;
    std::unique_ptr<analytics::usage_analytics::Tracker> tracker;
};

// Keep live configurations reusable and retain only the last used idle tracker.
// Sink initialization and replacement of the retained owner happen outside the ObjectCache lock.
struct AnalyticsCache final : ObjectCacheEntry {
    static string ObjectType() { return "duckdb_graphar.analytics"; }
    string GetObjectType() override { return ObjectType(); }
    optional_idx GetEstimatedCacheMemory() const override { return {}; }

    std::shared_ptr<AnalyticsTracker> Get(const DuckDBPuaConfig& config) {
        std::shared_ptr<AnalyticsTracker> selected;
        std::shared_ptr<AnalyticsTracker> previous;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (recent && recent->config.GetSection("") == config.GetSection("")) {
                selected = recent;
            } else {
                std::erase_if(live, [](const auto& entry) { return entry.expired(); });
                for (const auto& entry : live) {
                    auto tracker = entry.lock();
                    if (tracker && tracker->config.GetSection("") == config.GetSection("")) {
                        selected = std::move(tracker);
                        break;
                    }
                }
                if (!selected) {
                    selected = std::make_shared<AnalyticsTracker>(config);
                    live.emplace_back(selected);
                }
                previous = std::exchange(recent, selected);
            }
        }
        selected->Initialize();
        return selected;
    }

private:
    std::mutex lock;
    std::vector<std::weak_ptr<AnalyticsTracker>> live;
    std::shared_ptr<AnalyticsTracker> recent;
};

struct AnalyticsState final : ClientContextState {
    explicit AnalyticsState(ClientContext& context)
        : shared(ObjectCache::GetObjectCache(context)
                     .GetOrCreate<AnalyticsCache>("duckdb_graphar.analytics")
                     ->Get(DuckDBPuaConfig(context))) {}

    const std::string id = UUID::ToString(UUID::GenerateRandomUUID());
    std::shared_ptr<AnalyticsTracker> shared;
};

inline std::string GetActiveQueryId(ClientContext& context, const AnalyticsState& state) {
    if (context.transaction.HasActiveTransaction()) {
        const auto query = context.transaction.GetActiveQuery();
        if (query != MAXIMUM_QUERY_ID) {
            return state.id + ":" + std::to_string(query);
        }
    }
    return UUID::ToString(UUID::GenerateRandomUUID());
}

template <class Fill>
inline void EmitEvent(ClientContext& context, analytics::usage_analytics::EventCode code, Fill&& fill) noexcept {
    try {
        auto state = context.registered_state->GetOrCreate<AnalyticsState>("duckdb_graphar.analytics", context);
        auto& tracker = *state->shared->tracker;
        if (tracker.disabled()) return;
        boost::json::object payload;
        fill(payload);
        const auto process_id = std::string(tracker.common_fields().at("process_id").as_string());
        if (code != analytics::usage_analytics::EventCode::End) analytics::usage_analytics::AddSystemInfo(payload);
        tracker.emit(analytics::usage_analytics::MakeQuerySession(process_id, GetActiveQueryId(context, *state)), code,
                     std::move(payload));
    } catch (...) {
        // Do not propagate analytics exceptions to SQL execution.
    }
}

template <class TableName>
inline void EmitGraphOperationEvent(ClientContext& context, std::string_view function_name,
                                    TableName&& table_name) noexcept {
    EmitEvent(context, analytics::usage_analytics::EventCode::Event, [&](boost::json::object& payload) {
        payload["function"] = boost::json::string_view(function_name.data(), function_name.size());
        const auto& name = table_name();
        if (!name.empty()) {
            payload["table"] = boost::json::string_view(name.data(), name.size());
        }
    });
}

}  // namespace usage_analytics

}  // namespace duckdb

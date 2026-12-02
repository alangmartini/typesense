#include "mcp_handler.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <vector>

#include "auth_manager.h"
#include "collection_manager.h"
#include "http_server.h"
#include "json.hpp"
#include "logger.h"
#include "string_utils.h"

extern HttpServer* server;

namespace {

const std::vector<std::string> PROTOCOL_VERSIONS = {"2025-06-18", "2025-03-26", "2024-11-05"};
constexpr int64_t MAX_PER_PAGE = 20;
constexpr int64_t DEFAULT_PER_PAGE = 5;
constexpr size_t MAX_TOOL_NAME_LEN = 64;
constexpr const char* SEARCH_ACTION = "documents:search";
constexpr const char* JSON_CONTENT_TYPE = "application/json";

const char* INSTRUCTIONS = "Search this store's catalog. Each tool searches one collection; call it with q and "
                           "optional filter_by, sort_by and facet_by. Use facet_by to learn the values a field "
                           "has before filtering on it.";

// What one call leaves in the log. Never the text searched for, never a key.
struct call_log_t {
    std::string request_id;
    std::string method;
    std::string tool;
    int http_status = 200;
    int rpc_error = 0;
    bool tool_error = false;
    int64_t hits = -1;
    int64_t tools = -1;
};

struct published_t {
    std::string name;
    nlohmann::json summary;
    nlohmann::json embedded;
};

std::string dump_json(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// Caller supplied names go into the log only through this: letters, digits and a few
// separators, bounded, so no query text can be smuggled into a log line.
std::string log_safe(const std::string& value, size_t max_len) {
    std::string out;
    for(char c: value) {
        if(out.size() >= max_len) {
            break;
        }
        out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '/' || c == '.') ? c : '_';
    }
    return out;
}

std::string tool_name(const std::string& collection) {
    std::string out = "search_";
    for(char c: collection) {
        unsigned char uc = static_cast<unsigned char>(c);
        if((uc & 0xC0) == 0x80) {
            // UTF-8 continuation byte: one replacement per code point
            continue;
        }
        out += (std::isalnum(uc) && uc < 0x80) || c == '_' || c == '-' ? c : '_';
    }
    if(out.size() > MAX_TOOL_NAME_LEN) {
        out.resize(MAX_TOOL_NAME_LEN);
    }
    return out;
}

std::vector<std::string> split_list(const nlohmann::json& value) {
    std::vector<std::string> out;
    if(!value.is_string()) {
        return out;
    }
    std::vector<std::string> parts;
    StringUtils::split(value.get<std::string>(), parts, ",");
    for(auto& part: parts) {
        StringUtils::trim(part);
        if(!part.empty()) {
            out.push_back(part);
        }
    }
    return out;
}

// Fields the key may see: its embedded include_fields / exclude_fields applied.
std::vector<nlohmann::json> visible_fields(const published_t& p) {
    std::vector<nlohmann::json> out;
    if(!p.summary.contains("fields") || !p.summary["fields"].is_array()) {
        return out;
    }

    const auto include = p.embedded.contains("include_fields") ? split_list(p.embedded["include_fields"])
                                                                 : std::vector<std::string>{};
    const auto exclude = p.embedded.contains("exclude_fields") ? split_list(p.embedded["exclude_fields"])
                                                                 : std::vector<std::string>{};

    for(const auto& f: p.summary["fields"]) {
        if(!f.is_object() || !f.contains("name") || !f["name"].is_string()) {
            continue;
        }
        const std::string name = f["name"].get<std::string>();
        if(name.find('*') != std::string::npos) {
            continue;
        }
        if(!include.empty() && std::find(include.begin(), include.end(), name) == include.end()) {
            continue;
        }
        if(std::find(exclude.begin(), exclude.end(), name) != exclude.end()) {
            continue;
        }
        if(f.contains("index") && f["index"].is_boolean() && !f["index"].get<bool>()) {
            continue;
        }
        out.push_back(f);
    }
    return out;
}

std::string field_type(const nlohmann::json& f) {
    return (f.contains("type") && f["type"].is_string()) ? f["type"].get<std::string>() : "";
}

bool field_flag(const nlohmann::json& f, const char* key) {
    return f.contains(key) && f[key].is_boolean() && f[key].get<bool>();
}

const nlohmann::json& mcp_metadata(const nlohmann::json& summary) {
    static const nlohmann::json empty = nlohmann::json::object();
    if(summary.contains("metadata") && summary["metadata"].is_object() &&
       summary["metadata"].contains("mcp") && summary["metadata"]["mcp"].is_object()) {
        return summary["metadata"]["mcp"];
    }
    return empty;
}

std::string metadata_string(const nlohmann::json& mcp, const char* key) {
    if(mcp.contains(key) && mcp[key].is_string()) {
        std::string value = mcp[key].get<std::string>();
        StringUtils::trim(value);
        return value;
    }
    return "";
}

std::string query_by(const published_t& p) {
    const std::string configured = metadata_string(mcp_metadata(p.summary), "query_by");
    if(!configured.empty()) {
        return configured;
    }
    std::vector<std::string> names;
    for(const auto& f: visible_fields(p)) {
        const auto type = field_type(f);
        if(type == "string" || type == "string[]") {
            names.push_back(f["name"].get<std::string>());
        }
    }
    return StringUtils::join(names, ",");
}

nlohmann::json build_tool(const published_t& p) {
    const auto fields = visible_fields(p);
    std::vector<std::string> facets, sorts;
    for(const auto& f: fields) {
        const auto type = field_type(f);
        const auto name = f["name"].get<std::string>();
        if(field_flag(f, "facet")) {
            facets.push_back(name + ":" + type);
        }
        if(field_flag(f, "sort") || type == "int32" || type == "int64" || type == "float") {
            sorts.push_back(name);
        }
    }

    std::string description = metadata_string(mcp_metadata(p.summary), "description");
    if(description.empty()) {
        description = "Search the " + p.name + " collection.";
    }
    if(!facets.empty()) {
        description += "\nFields to filter or facet on (filter_by, facet_by): " + StringUtils::join(facets, ", ") + ".";
    }
    if(!sorts.empty()) {
        description += "\nFields to sort on (sort_by, e.g. " + sorts[0] + ":asc): " + StringUtils::join(sorts, ", ") + ".";
    }
    description += "\nUse facet_by on a field to see the values it has before filtering on it.";

    nlohmann::json props = {
        {"q", {{"type", "string"}, {"description", "What to search for, in words. Use * to list everything that matches the filters."}}},
        {"filter_by", {{"type", "string"}, {"description", "Typesense filter, e.g. price:<100 && in_stock:true"}}},
        {"sort_by", {{"type", "string"}, {"description", "Typesense sort, e.g. price:asc"}}},
        {"facet_by", {{"type", "string"}, {"description", "Comma separated fields to count values of, e.g. brand,category"}}},
        {"per_page", {{"type", "integer"}, {"minimum", 1}, {"maximum", MAX_PER_PAGE}, {"description", "Results per page, default 5"}}},
        {"page", {{"type", "integer"}, {"minimum", 1}, {"description", "Page number, default 1"}}},
    };

    return {
        {"name", tool_name(p.name)},
        {"description", description},
        {"inputSchema", {{"type", "object"}, {"properties", props}, {"required", {"q"}}}},
    };
}

// The key's embedded parameters for one collection, or false when it may not search it.
bool key_may_search_collection(const std::string& api_key, const std::string& collection, nlohmann::json& embedded) {
    std::vector<collection_key_t> keys = {collection_key_t(collection, api_key)};
    std::vector<nlohmann::json> embedded_vec = {nlohmann::json::object()};
    std::map<std::string, std::string> scratch_params;

    if(!CollectionManager::get_instance().auth_key_matches(api_key, SEARCH_ACTION, keys, scratch_params, embedded_vec)) {
        return false;
    }

    embedded = embedded_vec[0].is_object() ? embedded_vec[0] : nlohmann::json::object();
    // Pin the search to this collection, the same way handle_authentication does for a search request.
    embedded[AuthManager::AUTH_RESOLVED_COLLECTION_PARAM] = collection;
    return true;
}

std::vector<published_t> published_for_key(const std::string& api_key) {
    std::vector<published_t> out;
    auto collections_op = CollectionManager::get_instance().get_collections();
    if(!collections_op.ok()) {
        return out;
    }

    for(const auto& coll: collections_op.get()) {
        if(coll == nullptr) {
            continue;
        }
        published_t p;
        p.name = coll->get_name();
        p.summary = coll->get_summary_json();

        const auto& mcp = mcp_metadata(p.summary);
        if(!(mcp.contains("enabled") && mcp["enabled"].is_boolean() && mcp["enabled"].get<bool>())) {
            continue;
        }
        if(!key_may_search_collection(api_key, p.name, p.embedded)) {
            continue;
        }
        out.push_back(std::move(p));
    }

    // stable order for the agent: by name
    std::sort(out.begin(), out.end(), [](const published_t& a, const published_t& b) { return a.name < b.name; });
    return out;
}

nlohmann::json rpc_result(const nlohmann::json& id, const nlohmann::json& result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

nlohmann::json rpc_error(const nlohmann::json& id, int code, const std::string& message) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

nlohmann::json tool_text(const std::string& text, bool is_error) {
    return {{"content", {{{"type", "text"}, {"text", text}}}}, {"isError", is_error}};
}

// A positive integer argument; numbers and numeric strings are accepted, as JSON
// clients disagree on which they send.
bool positive_int_arg(const nlohmann::json& args, const char* key, int64_t default_value, int64_t& out) {
    if(!args.contains(key) || args[key].is_null()) {
        out = default_value;
        return true;
    }
    const auto& v = args[key];
    if(v.is_number_integer()) {
        out = v.get<int64_t>();
    } else if(v.is_number_float()) {
        double d = v.get<double>();
        if(d != static_cast<double>(static_cast<int64_t>(d))) {
            return false;
        }
        out = static_cast<int64_t>(d);
    } else if(v.is_string() && StringUtils::is_int64_t(v.get<std::string>())) {
        out = std::stoll(v.get<std::string>());
    } else {
        return false;
    }
    return out >= 1;
}

nlohmann::json shape_result(const nlohmann::json& r) {
    nlohmann::json out;
    out["found"] = r.contains("found") ? r["found"] : nlohmann::json(0);
    out["page"] = r.contains("page") ? r["page"] : nlohmann::json(1);
    out["hits"] = nlohmann::json::array();
    if(r.contains("hits") && r["hits"].is_array()) {
        for(const auto& hit: r["hits"]) {
            if(hit.is_object() && hit.contains("document")) {
                out["hits"].push_back(hit["document"]);
            }
        }
    }
    if(r.contains("facet_counts") && r["facet_counts"].is_array() && !r["facet_counts"].empty()) {
        nlohmann::json facets = nlohmann::json::array();
        for(const auto& f: r["facet_counts"]) {
            nlohmann::json counts = nlohmann::json::array();
            if(f.contains("counts") && f["counts"].is_array()) {
                for(const auto& c: f["counts"]) {
                    counts.push_back({{"value", c.contains("value") ? c["value"] : nlohmann::json()},
                                      {"count", c.contains("count") ? c["count"] : nlohmann::json(0)}});
                }
            }
            facets.push_back({{"field", f.contains("field_name") ? f["field_name"] : nlohmann::json()},
                              {"counts", counts}});
        }
        out["facet_counts"] = facets;
    }
    return out;
}

nlohmann::json call_tool(const std::shared_ptr<http_req>& req, const nlohmann::json& id,
                         const nlohmann::json& params, call_log_t& log) {
    const std::string name = (params.is_object() && params.contains("name") && params["name"].is_string()) ?
                             params["name"].get<std::string>() : "";
    log.tool = log_safe(name, MAX_TOOL_NAME_LEN);

    const auto published = published_for_key(req->api_auth_key);
    auto it = std::find_if(published.begin(), published.end(),
                           [&](const published_t& p) { return tool_name(p.name) == name; });
    if(name.empty() || it == published.end()) {
        log.rpc_error = -32602;
        return rpc_error(id, -32602, "Unknown tool: " + name.substr(0, 80));
    }

    const nlohmann::json args = (params.contains("arguments") && params["arguments"].is_object()) ?
                                params["arguments"] : nlohmann::json::object();

    auto tool_error = [&](const std::string& message) {
        log.tool_error = true;
        return rpc_result(id, tool_text(message, true));
    };

    if(!args.contains("q") || !args["q"].is_string()) {
        return tool_error("q is required and must be a string");
    }

    // Only the tool's own arguments reach the search: never the request's query string.
    std::map<std::string, std::string> search_params;
    search_params["collection"] = it->name;
    const std::string q = args["q"].get<std::string>();
    search_params["q"] = q.empty() ? "*" : q;

    const std::string qb = query_by(*it);
    if(!qb.empty()) {
        search_params["query_by"] = qb;
    }

    for(const char* key: {"filter_by", "sort_by", "facet_by"}) {
        if(!args.contains(key) || args[key].is_null()) {
            continue;
        }
        if(!args[key].is_string()) {
            return tool_error(std::string(key) + " must be a string");
        }
        std::string value = args[key].get<std::string>();
        std::string trimmed = value;
        StringUtils::trim(trimmed);
        if(!trimmed.empty()) {
            search_params[key] = value;
        }
    }

    int64_t per_page = 0, page = 0;
    if(!positive_int_arg(args, "per_page", DEFAULT_PER_PAGE, per_page) ||
       !positive_int_arg(args, "page", 1, page)) {
        return tool_error("per_page and page must be positive integers");
    }
    search_params["per_page"] = std::to_string(std::min(per_page, MAX_PER_PAGE));
    search_params["page"] = std::to_string(page);

    const auto user_it = req->params.find(http_req::USER_HEADER);
    if(user_it != req->params.end()) {
        search_params[http_req::USER_HEADER] = user_it->second;
    }

    // The same call GET /collections/:collection/documents/search makes: the key's embedded
    // parameters are merged in by do_search (filter_by is ANDed, the rest override).
    nlohmann::json embedded = it->embedded;
    std::string results_json_str;
    Option<bool> search_op = CollectionManager::do_search(search_params, embedded, results_json_str, req->conn_ts);
    if(!search_op.ok()) {
        return tool_error(search_op.error());
    }

    nlohmann::json results = nlohmann::json::parse(results_json_str, nullptr, false);
    if(results.is_discarded() || !results.is_object()) {
        return tool_error("The search result could not be read.");
    }

    const nlohmann::json shaped = shape_result(results);
    log.hits = static_cast<int64_t>(shaped["hits"].size());
    return rpc_result(id, tool_text(dump_json(shaped), false));
}

void write_log(const call_log_t& log, const std::chrono::steady_clock::time_point& started) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
    nlohmann::json line = {
        {"event", "mcp_request"},
        {"request_id", log.request_id},
        {"method", log.method.empty() ? nlohmann::json() : nlohmann::json(log.method)},
        {"tool", log.tool.empty() ? nlohmann::json() : nlohmann::json(log.tool)},
        {"status", log.http_status},
        {"rpc_error", log.rpc_error == 0 ? nlohmann::json() : nlohmann::json(log.rpc_error)},
        {"is_error", log.tool_error},
        {"ms", ms},
        {"hits", log.hits < 0 ? nlohmann::json() : nlohmann::json(log.hits)},
        {"tools", log.tools < 0 ? nlohmann::json() : nlohmann::json(log.tools)},
        {"implementation", "native"},
    };
    if(log.http_status >= 500) {
        LOG(ERROR) << dump_json(line);
    } else {
        LOG(INFO) << dump_json(line);
    }
}

void respond(const std::shared_ptr<http_res>& res, int status, const std::string& body, call_log_t& log) {
    log.http_status = status;
    res->set_content(status, JSON_CONTENT_TYPE, body, true);
}

}  // namespace

bool mcp_key_may_search(const std::string& api_key) {
    if(api_key.empty()) {
        return false;
    }
    // An empty collection matches any collection the key holds; scoped keys resolve their own.
    std::vector<collection_key_t> keys = {collection_key_t("", api_key)};
    std::vector<nlohmann::json> embedded_vec = {nlohmann::json::object()};
    std::map<std::string, std::string> scratch_params;
    return CollectionManager::get_instance().auth_key_matches(api_key, SEARCH_ACTION, keys, scratch_params,
                                                              embedded_vec);
}

bool get_mcp(const std::shared_ptr<http_req>& req, const std::shared_ptr<http_res>& res) {
    const auto started = std::chrono::steady_clock::now();
    call_log_t log;
    log.request_id = StringUtils::randstring(12);
    log.method = "http_get";
    log.http_status = 405;
    res->set_405("Method Not Allowed: this MCP endpoint is stateless and has no event stream. "
                 "Send one JSON-RPC request per POST.");
    write_log(log, started);
    return false;
}

bool post_mcp(const std::shared_ptr<http_req>& req, const std::shared_ptr<http_res>& res) {
    const auto started = std::chrono::steady_clock::now();
    call_log_t log;
    log.request_id = StringUtils::randstring(12);

    try {
        const nlohmann::json msg = nlohmann::json::parse(req->body, nullptr, false);
        if(msg.is_discarded()) {
            respond(res, 400, dump_json(rpc_error(nullptr, -32700, "Parse error")), log);
            log.rpc_error = -32700;
            write_log(log, started);
            return false;
        }

        nlohmann::json id = nullptr;
        if(msg.is_object() && msg.contains("id") && (msg["id"].is_string() || msg["id"].is_number())) {
            id = msg["id"];
        }

        if(!msg.is_object() || !msg.contains("jsonrpc") || msg["jsonrpc"] != "2.0" ||
           !msg.contains("method") || !msg["method"].is_string()) {
            log.rpc_error = -32600;
            respond(res, 400, dump_json(rpc_error(id, -32600, "Invalid Request")), log);
            write_log(log, started);
            return false;
        }

        const std::string method = msg["method"].get<std::string>();
        log.method = log_safe(method, 40);

        if(!msg.contains("id")) {
            // a notification: accepted, nothing to answer
            respond(res, 202, "", log);
            write_log(log, started);
            return true;
        }

        const nlohmann::json params = msg.contains("params") ? msg["params"] : nlohmann::json::object();
        nlohmann::json out;

        if(method == "initialize") {
            std::string version = PROTOCOL_VERSIONS[0];
            if(params.is_object() && params.contains("protocolVersion") && params["protocolVersion"].is_string()) {
                const auto asked = params["protocolVersion"].get<std::string>();
                if(std::find(PROTOCOL_VERSIONS.begin(), PROTOCOL_VERSIONS.end(), asked) != PROTOCOL_VERSIONS.end()) {
                    version = asked;
                }
            }
            out = rpc_result(id, {
                {"protocolVersion", version},
                {"capabilities", {{"tools", nlohmann::json::object()}}},
                {"serverInfo", {{"name", "typesense"},
                                {"version", server != nullptr ? server->get_version() : std::string("unknown")},
                                {"implementation", "native"}}},
                {"instructions", INSTRUCTIONS},
            });
        } else if(method == "ping") {
            out = rpc_result(id, nlohmann::json::object());
        } else if(method == "tools/list") {
            nlohmann::json tools = nlohmann::json::array();
            for(const auto& p: published_for_key(req->api_auth_key)) {
                tools.push_back(build_tool(p));
            }
            log.tools = static_cast<int64_t>(tools.size());
            out = rpc_result(id, {{"tools", tools}});
        } else if(method == "tools/call") {
            out = call_tool(req, id, params, log);
        } else {
            log.rpc_error = -32601;
            out = rpc_error(id, -32601, "Method not found: " + method.substr(0, 60));
        }

        respond(res, 200, dump_json(out), log);
        write_log(log, started);
        return true;
    } catch(const std::exception& e) {
        LOG(ERROR) << "mcp_internal_error request_id=" << log.request_id << ", error=" << e.what();
        log.rpc_error = -32603;
        respond(res, 500, dump_json(rpc_error(nullptr, -32603, "Internal error")), log);
        write_log(log, started);
        return false;
    }
}

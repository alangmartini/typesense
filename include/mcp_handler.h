#pragma once

// A prototype Model Context Protocol endpoint (POST /mcp), registered only when the
// server runs with --enable-mcp. Stateless streamable HTTP: one JSON-RPC 2.0 request
// per POST, a plain JSON response, no session id and no event stream.
//
// Every collection whose metadata.mcp.enabled is true, and on which the request's key
// may run documents:search, becomes one tool, search_<collection>. A tool call runs
// through CollectionManager::do_search with the key's own embedded parameters, the
// same path as GET /collections/:collection/documents/search, so a scoped key's
// filter_by, include_fields, exclude_fields and limit_hits cannot be overridden.

#include <memory>
#include <string>
#include "http_data.h"

bool post_mcp(const std::shared_ptr<http_req>& req, const std::shared_ptr<http_res>& res);

// GET /mcp answers 405: this server never opens an event stream.
bool get_mcp(const std::shared_ptr<http_req>& req, const std::shared_ptr<http_res>& res);

// Route level check for POST /mcp: the key may run documents:search somewhere. Which
// collections it may search is decided per collection inside the handler.
bool mcp_key_may_search(const std::string& api_key);

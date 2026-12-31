#pragma once

#include "http_server.hpp"
#include "store.hpp"

namespace sakura::api {

bool autotag_worker_authorized(const core::Store& store, const http::Request& req);
bool autotag_worker_routes(core::Store& store, const http::Request& req, http::Response& resp, bool is_admin_csrf_ok);
bool autotag_admin_routes(core::Store& store, const http::Request& req, http::Response& resp);

} // namespace sakura::api

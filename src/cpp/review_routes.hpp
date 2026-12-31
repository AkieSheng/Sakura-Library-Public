#pragma once

#include "http_server.hpp"
#include "store.hpp"

namespace sakura::api {

bool review_routes(core::Store& store, const http::Request& req, http::Response& resp,
                   const std::string& user_id, bool is_admin);

}

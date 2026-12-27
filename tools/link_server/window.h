#pragma once

namespace app { class HubServer; }

int run_server_window(app::HubServer &server, int expected, bool launcher);

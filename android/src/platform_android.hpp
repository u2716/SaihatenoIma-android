#pragma once
#include "winrecomp/platform.hpp"
#include <memory>
#include <string>
struct android_app;
namespace wr {
// data: the app's external files directory (game data, fonts/, saves, logs).
std::unique_ptr<PlatformHost> make_android_host(android_app* app,const std::string& data);
}

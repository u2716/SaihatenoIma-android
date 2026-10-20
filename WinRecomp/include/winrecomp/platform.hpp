#pragma once
// Host platform seam for the portable GUI (--portable-gui, and every
// non-Windows build). The guest's windows, message queue, DCs and fonts are
// emulated inside the runtime; a PlatformHost only shows the finished client
// canvas, delivers pointer/key input and locates font files.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
namespace wr {
class Process;
struct HostEvent {
    enum Kind { mouse_move, mouse_down, mouse_up, key_down, key_up, quit } kind{mouse_move};
    int x{}, y{};          // client coordinates of the guest window
    unsigned button{};     // 0 left, 1 right, 2 middle
    unsigned vk{};         // Windows virtual-key code
};
struct PlatformHost {
    virtual ~PlatformHost() = default;
    // Called on the guest thread after every presentation (BGRX, top-down).
    virtual void present(const std::uint32_t* bgrx, unsigned width, unsigned height) = 0;
    virtual bool poll(HostEvent& event) = 0;
    // Blocks until input may be pending or `milliseconds` elapse.
    virtual void wait(unsigned milliseconds) = 0;
    // Font file for a face name given in UTF-8 ("" = default Japanese font); index selects the TTC face.
    virtual std::string font_file(const std::string& face_utf8, int& index) = 0;
};
// The composed client canvas (BGRX, top-down) of the last presentation.
namespace frame_canvas { extern std::vector<std::uint32_t> pixels; extern unsigned width, height; }
void set_platform_host(std::unique_ptr<PlatformHost> host);
PlatformHost* platform_host();
#ifdef _WIN32
// Test host: a plain Win32 window showing the canvas (honours --background).
std::unique_ptr<PlatformHost> make_win32_platform_host(Process& process);
#endif
}

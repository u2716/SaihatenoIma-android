#pragma once
#include <memory>
#include <cstdint>
#include <string>
#include <vector>
namespace wr {
class Process;
// Native COM pointers stay behind read-only guest objects/vtables. This is a
// bounded DirectDraw 7 boundary, not arbitrary COM or a Direct3D renderer.
class DirectDrawBackend {
public:
    virtual ~DirectDrawBackend()=default;
    virtual void shutdown() noexcept=0;
    virtual std::string report() const=0;
};
std::unique_ptr<DirectDrawBackend> install_directdraw(Process&);
// Portable software DirectDraw 1/2 (guest-memory surfaces); see softdraw.cpp.
std::unique_ptr<DirectDrawBackend> install_soft_directdraw(Process&);
void host_present(Process&,std::uint32_t hwnd_token,int x,int y,int w,int h,const std::uint32_t* bgrx,unsigned sw,unsigned sh);
// Writes a pending WINRECOMP_SNAPSHOT request from the last presented frame.
void frame_snapshot_poll();
// Same, for an overlay composed on top of the canvas (runtime-drawn menus/dialogs).
void frame_snapshot_poll(const std::vector<std::uint32_t>& pixels,unsigned width,unsigned height);
}

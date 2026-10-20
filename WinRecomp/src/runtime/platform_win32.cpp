// Windows PlatformHost for exercising the portable GUI: one plain window that
// shows the guest canvas and turns its own mouse/keyboard messages into
// HostEvents. The guest never sees this window.
#ifdef _WIN32
#include "winrecomp/platform.hpp"
#include "winrecomp/process.hpp"
#include "winrecomp/companion.hpp"
#include <windows.h>
#include <windowsx.h>
#include <deque>
#include <string>
#include <vector>
namespace wr {
namespace {
class Win32Host final : public PlatformHost {
    HWND hwnd_{};std::deque<HostEvent> events_;std::vector<std::uint32_t> frame_;unsigned fw_{},fh_{};int cw_{800},ch_{600};
    static LRESULT CALLBACK proc(HWND h,UINT m,WPARAM w,LPARAM l){
        auto* self=reinterpret_cast<Win32Host*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(!self)return DefWindowProcW(h,m,w,l);
        auto mouse=[&](HostEvent::Kind k,unsigned button){HostEvent e;e.kind=k;e.button=button;e.x=GET_X_LPARAM(l)*int(self->fw_?self->fw_:800)/std::max(1,self->cw_);e.y=GET_Y_LPARAM(l)*int(self->fh_?self->fh_:600)/std::max(1,self->ch_);self->events_.push_back(e);};
        switch(m){
        case WM_MOUSEMOVE:mouse(HostEvent::mouse_move,0);return 0;
        case WM_LBUTTONDOWN:mouse(HostEvent::mouse_down,0);return 0;
        case WM_LBUTTONUP:mouse(HostEvent::mouse_up,0);return 0;
        case WM_RBUTTONDOWN:mouse(HostEvent::mouse_down,1);return 0;
        case WM_RBUTTONUP:mouse(HostEvent::mouse_up,1);return 0;
        case WM_KEYDOWN:   // F1 history, F2 auto, F3 skip toggle, F4 hide text, F5 save, F6 load (companion actions)
            if(w>=VK_F1 && w<=VK_F6){if(!(l&0x40000000)){static bool skip=false;
                switch(w){case VK_F1:companion_post(40030);break;case VK_F2:companion_post(companion_click_at(389,591));break;case VK_F3:skip=!skip;companion_post(skip?companion_skip_on:companion_skip_off);break;
                case VK_F4:companion_post(40010);break;case VK_F5:companion_post(40008);break;default:companion_post(40007);break;}}return 0;}
            [[fallthrough]];
        case WM_KEYUP:{HostEvent e;e.kind=m==WM_KEYDOWN?HostEvent::key_down:HostEvent::key_up;e.vk=unsigned(w);self->events_.push_back(e);return 0;}
        case WM_CLOSE:{HostEvent e;e.kind=HostEvent::quit;self->events_.push_back(e);return 0;}
        case WM_SIZE:if(w!=SIZE_MINIMIZED && LOWORD(l) && HIWORD(l)){self->cw_=LOWORD(l);self->ch_=HIWORD(l);}return 0;
        case WM_PAINT:{PAINTSTRUCT ps;HDC dc=BeginPaint(h,&ps);self->blit(dc);EndPaint(h,&ps);return 0;}
        case WM_ERASEBKGND:return 1;
        default:return DefWindowProcW(h,m,w,l);
        }
    }
    void blit(HDC dc){
        if(frame_.empty())return;BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=LONG(fw_);info.bmiHeader.biHeight=-LONG(fh_);info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
        SetStretchBltMode(dc,COLORONCOLOR);StretchDIBits(dc,0,0,cw_,ch_,0,0,int(fw_),int(fh_),frame_.data(),&info,DIB_RGB_COLORS,SRCCOPY);
    }
public:
    explicit Win32Host(bool background){
        WNDCLASSW wc{};wc.lpfnWndProc=proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"WinRecompPortableHost";wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));RegisterClassW(&wc);
        RECT r{0,0,800,600};AdjustWindowRect(&r,WS_OVERLAPPEDWINDOW,FALSE);
        hwnd_=CreateWindowW(wc.lpszClassName,L"WinRecomp (portable GUI)",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,r.right-r.left,r.bottom-r.top,nullptr,nullptr,wc.hInstance,nullptr);
        SetWindowLongPtrW(hwnd_,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(this));
        ShowWindow(hwnd_,background?SW_SHOWMINNOACTIVE:SW_SHOW);
    }
    ~Win32Host() override{if(hwnd_)DestroyWindow(hwnd_);}
    void present(const std::uint32_t* bgrx,unsigned w,unsigned h) override{
        frame_.assign(bgrx,bgrx+std::size_t(w)*h);fw_=w;fh_=h;
        if(!IsIconic(hwnd_)){HDC dc=GetDC(hwnd_);blit(dc);ReleaseDC(hwnd_,dc);}
    }
    bool poll(HostEvent& e) override{
        MSG m;while(PeekMessageW(&m,nullptr,0,0,PM_REMOVE)){TranslateMessage(&m);DispatchMessageW(&m);}
        if(events_.empty())return false;e=events_.front();events_.pop_front();return true;
    }
    void wait(unsigned ms) override{if(events_.empty())MsgWaitForMultipleObjects(0,nullptr,FALSE,ms,QS_ALLINPUT);}
    std::string font_file(const std::string& face,int& index) override{
        index=0;char windir[MAX_PATH]{};GetWindowsDirectoryA(windir,MAX_PATH);const std::string fonts=std::string(windir)+"\\Fonts\\";
        if(face.find("\xE6\x98\x8E\xE6\x9C\x9D")!=std::string::npos || face.find("Mincho")!=std::string::npos)return fonts+"msmincho.ttc";   // 明朝
        if(face.find("SimHei")!=std::string::npos || face.find("\xE9\xBB\x91\xE4\xBD\x93")!=std::string::npos)return fonts+"simhei.ttf";   // �S
        return fonts+"msgothic.ttc";
    }
};
}
std::unique_ptr<PlatformHost> make_win32_platform_host(Process& process){return std::make_unique<Win32Host>(process.options.background);}
}
#endif

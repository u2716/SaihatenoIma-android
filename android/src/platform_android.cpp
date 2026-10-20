// Android PlatformHost: shows the guest canvas on the NativeActivity window
// (letterboxed to the canvas aspect, scaled by the compositor) and turns touch,
// keys and gamepad input into guest mouse/keyboard input. Presses and releases
// follow the real finger/button, because the game polls button state.
//   touch: one finger = left button; a second finger = right button
//   gamepad: A = left button at the cursor, B/Back = right button, Start = right button (menu),
//            left stick / hat / D-pad = cursor, X = hide text, Y = history, L1 = auto,
//            R1 (held) = Ctrl (skip), Select = next lower-screen tab
#include "platform_android.hpp"
#include "winrecomp/companion.hpp"
#include <android/input.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <sys/stat.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <string>
#include <vector>
namespace wr {
namespace {
using Clock=std::chrono::steady_clock;
bool exists(const std::string& p){struct stat st{};return ::stat(p.c_str(),&st)==0;}
// 12x19 arrow cursor: '#' outline, '.' fill.
const char* const ARROW[]={
    "#","##","#.#","#..#","#...#","#....#","#.....#","#......#","#.......#","#........#","#.........#","#..........#",
    "#......#####","#...#..#","#..##..#","#.#  #..#","##   #..#","#     #..#","      ###"};
class AndroidHost final : public PlatformHost {
    android_app* app_;std::string data_;std::deque<HostEvent> events_;
    int buf_w_{},buf_h_{},off_x_{},off_y_{};unsigned canvas_w_{800},canvas_h_{600};
    float cx_{400},cy_{520};bool paused_{false};int second_finger_{-1};
    float stick_x_{},stick_y_{},hat_x_{},hat_y_{};Clock::time_point tick_{Clock::now()},cursor_until_{},last_redraw_{};
    std::vector<std::uint32_t> last_;unsigned last_w_{},last_h_{};
    int ix() const{return int(cx_);}int iy() const{return int(cy_);}
    void push(HostEvent::Kind k,unsigned button=0,unsigned vk=0){HostEvent e;e.kind=k;e.x=ix();e.y=iy();e.button=button;e.vk=vk;events_.push_back(e);}
    void show_cursor(){cursor_until_=Clock::now()+std::chrono::seconds(4);}
    void move_cursor(float x,float y){cx_=std::clamp(x,0.f,float(canvas_w_-1));cy_=std::clamp(y,0.f,float(canvas_h_-1));push(HostEvent::mouse_move);}
    // Window pixel -> guest client coordinate.
    void map(float wx,float wy,float& x,float& y){
        ANativeWindow* w=app_->window;if(!w || !buf_w_){x=wx;y=wy;return;}
        x=wx*float(buf_w_)/std::max(1,ANativeWindow_getWidth(w))-off_x_;y=wy*float(buf_h_)/std::max(1,ANativeWindow_getHeight(w))-off_y_;
    }
    static void on_cmd(android_app* app,int32_t cmd){
        auto* self=static_cast<AndroidHost*>(app->userData);if(!self)return;
        switch(cmd){
        case APP_CMD_PAUSE:self->paused_=true;break;
        case APP_CMD_RESUME:self->paused_=false;break;
        case APP_CMD_INIT_WINDOW:self->buf_w_=0;self->redraw();break;
        case APP_CMD_DESTROY:{HostEvent e;e.kind=HostEvent::quit;self->events_.push_back(e);break;}
        default:break;
        }
    }
    bool on_motion(AInputEvent* ev){
        const int32_t source=AInputEvent_getSource(ev),action=AMotionEvent_getAction(ev);const int32_t kind=action&AMOTION_EVENT_ACTION_MASK;
        if((source&AINPUT_SOURCE_JOYSTICK)==AINPUT_SOURCE_JOYSTICK || (source&AINPUT_SOURCE_GAMEPAD)==AINPUT_SOURCE_GAMEPAD){
            stick_x_=AMotionEvent_getAxisValue(ev,AMOTION_EVENT_AXIS_X,0);stick_y_=AMotionEvent_getAxisValue(ev,AMOTION_EVENT_AXIS_Y,0);
            hat_x_=AMotionEvent_getAxisValue(ev,AMOTION_EVENT_AXIS_HAT_X,0);hat_y_=AMotionEvent_getAxisValue(ev,AMOTION_EVENT_AXIS_HAT_Y,0);
            return true;
        }
        float x,y;map(AMotionEvent_getX(ev,0),AMotionEvent_getY(ev,0),x,y);
        cursor_until_={};
        switch(kind){
        case AMOTION_EVENT_ACTION_DOWN:second_finger_=-1;move_cursor(x,y);push(HostEvent::mouse_down,0);break;
        case AMOTION_EVENT_ACTION_MOVE:if(second_finger_<0)move_cursor(x,y);break;
        case AMOTION_EVENT_ACTION_POINTER_DOWN:   // second finger: end the left press, hold the right button instead
            if(second_finger_<0){second_finger_=(action&AMOTION_EVENT_ACTION_POINTER_INDEX_MASK)>>AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;push(HostEvent::mouse_up,0);push(HostEvent::mouse_down,1);}
            break;
        case AMOTION_EVENT_ACTION_POINTER_UP:if(second_finger_>=0){push(HostEvent::mouse_up,1);second_finger_=-2;}break;   // -2: ignore the last finger's release
        case AMOTION_EVENT_ACTION_UP:if(second_finger_==-1)push(HostEvent::mouse_up,0);else if(second_finger_>=0)push(HostEvent::mouse_up,1);second_finger_=-1;break;
        case AMOTION_EVENT_ACTION_CANCEL:push(HostEvent::mouse_up,0);push(HostEvent::mouse_up,1);second_finger_=-1;break;
        default:break;
        }
        return true;
    }
    bool on_key(AInputEvent* ev){
        const int32_t code=AKeyEvent_getKeyCode(ev),action=AKeyEvent_getAction(ev);
        if(action!=AKEY_EVENT_ACTION_DOWN && action!=AKEY_EVENT_ACTION_UP)return false;
        const bool down=action==AKEY_EVENT_ACTION_DOWN,first=down && AKeyEvent_getRepeatCount(ev)==0;
        auto button=[&](unsigned b){if(first)push(HostEvent::mouse_down,b);else if(!down)push(HostEvent::mouse_up,b);};
        switch(code){
        case AKEYCODE_BUTTON_A:case AKEYCODE_ENTER:case AKEYCODE_DPAD_CENTER:button(0);return true;
        case AKEYCODE_BUTTON_B:case AKEYCODE_BACK:case AKEYCODE_ESCAPE:case AKEYCODE_BUTTON_START:button(1);return true;
        case AKEYCODE_BUTTON_X:if(first)companion_post(40010);return true;                    // hide text window
        case AKEYCODE_BUTTON_Y:if(first)companion_post(40030);return true;                    // history
        case AKEYCODE_BUTTON_L1:if(first)companion_post(companion_click_at(389,591));return true;   // AUTO button
        case AKEYCODE_BUTTON_R1:case AKEYCODE_CTRL_LEFT:case AKEYCODE_CTRL_RIGHT:
            if(first)push(HostEvent::key_down,0,0x11);else if(!down)push(HostEvent::key_up,0,0x11);return true;
        case AKEYCODE_BUTTON_SELECT:if(first)companion_request_next_tab();return true;
        case AKEYCODE_DPAD_UP:case AKEYCODE_DPAD_DOWN:case AKEYCODE_DPAD_LEFT:case AKEYCODE_DPAD_RIGHT:
            if(down){const float step=24;show_cursor();
                move_cursor(cx_+(code==AKEYCODE_DPAD_LEFT?-step:code==AKEYCODE_DPAD_RIGHT?step:0),cy_+(code==AKEYCODE_DPAD_UP?-step:code==AKEYCODE_DPAD_DOWN?step:0));redraw();}
            return true;
        default:return false;
        }
    }
    static int32_t on_input(android_app* app,AInputEvent* ev){
        auto* self=static_cast<AndroidHost*>(app->userData);if(!self)return 0;
        if(AInputEvent_getType(ev)==AINPUT_EVENT_TYPE_MOTION)return self->on_motion(ev)?1:0;
        if(AInputEvent_getType(ev)==AINPUT_EVENT_TYPE_KEY)return self->on_key(ev)?1:0;
        return 0;
    }
    // Analog cursor: speed grows with stick deflection; the hat counts as full deflection.
    void update_cursor(){
        const auto now=Clock::now();const float dt=std::min(0.1f,std::chrono::duration<float>(now-tick_).count());tick_=now;
        float vx=std::fabs(stick_x_)>0.2f?stick_x_:0,vy=std::fabs(stick_y_)>0.2f?stick_y_:0;
        if(hat_x_!=0)vx=hat_x_;if(hat_y_!=0)vy=hat_y_;
        if(vx==0 && vy==0)return;
        const float mag=std::min(1.f,std::sqrt(vx*vx+vy*vy)),speed=900.f*mag*mag;
        move_cursor(cx_+vx/std::max(mag,0.001f)*speed*dt,cy_+vy/std::max(mag,0.001f)*speed*dt);show_cursor();
        if(now-last_redraw_>std::chrono::milliseconds(16))redraw();
    }
    void redraw(){if(!last_.empty())present(last_.data(),last_w_,last_h_);}
    void draw_cursor(std::uint32_t* dst,int stride,int bw,int bh){
        const int x0=off_x_+ix(),y0=off_y_+iy();
        for(int r=0;r<19;++r)for(int c=0;ARROW[r][c];++c){
            const char ch=ARROW[r][c];if(ch==' ')continue;const int x=x0+c,y=y0+r;if(x<0 || y<0 || x>=bw || y>=bh)continue;
            dst[std::size_t(y)*stride+x]=ch=='#'?0xff000000u:0xffffffffu;
        }
    }
    // Runs queued looper callbacks; the first wait may block for timeout_ms.
    void pump(int timeout_ms){
        int events=0;android_poll_source* source=nullptr;
        while(ALooper_pollOnce(timeout_ms,nullptr,&events,reinterpret_cast<void**>(&source))>=0){
            if(source)source->process(app_,source);
            if(app_->destroyRequested)break;
            timeout_ms=0;
        }
    }
public:
    AndroidHost(android_app* app,std::string data):app_(app),data_(std::move(data)){app_->userData=this;app_->onAppCmd=on_cmd;app_->onInputEvent=on_input;}
    ~AndroidHost() override{app_->onAppCmd=nullptr;app_->onInputEvent=nullptr;app_->userData=nullptr;}
    void present(const std::uint32_t* bgrx,unsigned w,unsigned h) override{
        if(bgrx!=last_.data()){last_.assign(bgrx,bgrx+std::size_t(w)*h);last_w_=w;last_h_=h;}
        ANativeWindow* win=app_->window;if(!win || !w || !h)return;canvas_w_=w;canvas_h_=h;last_redraw_=Clock::now();
        // Buffer with the window's aspect ratio; the canvas sits centred inside it.
        const int ww=std::max(1,ANativeWindow_getWidth(win)),wh=std::max(1,ANativeWindow_getHeight(win));
        int bw=int(w),bh=int(h);if(ww*int(h)>wh*int(w))bw=int(std::int64_t(h)*ww/wh);else bh=int(std::int64_t(w)*wh/ww);
        if(bw!=buf_w_ || bh!=buf_h_){ANativeWindow_setBuffersGeometry(win,bw,bh,WINDOW_FORMAT_RGBX_8888);buf_w_=bw;buf_h_=bh;off_x_=(bw-int(w))/2;off_y_=(bh-int(h))/2;}
        ANativeWindow_Buffer b;if(ANativeWindow_lock(win,&b,nullptr)!=0)return;
        auto* dst=static_cast<std::uint32_t*>(b.bits);
        for(int y=0;y<b.height;++y){
            std::uint32_t* row=dst+std::size_t(y)*b.stride;const int sy=y-off_y_;
            if(sy<0 || sy>=int(h)){std::fill(row,row+b.width,0xff000000u);continue;}
            const std::uint32_t* src=bgrx+std::size_t(sy)*w;
            for(int x=0;x<b.width;++x){const int sx=x-off_x_;if(sx<0 || sx>=int(w)){row[x]=0xff000000u;continue;}
                const std::uint32_t v=src[sx];row[x]=0xff000000u|((v&0xff)<<16)|(v&0xff00)|((v>>16)&0xff);}
        }
        if(Clock::now()<cursor_until_)draw_cursor(dst,b.stride,b.width,b.height);
        ANativeWindow_unlockAndPost(win);
    }
    bool poll(HostEvent& e) override{
        pump(0);while(paused_ && !app_->destroyRequested)pump(100);
        update_cursor();
        if(app_->destroyRequested && events_.empty()){e.kind=HostEvent::quit;return true;}
        if(events_.empty())return false;e=events_.front();events_.pop_front();return true;
    }
    void wait(unsigned ms) override{if(events_.empty())pump(int(std::min(ms,16u)));}
    std::string font_file(const std::string& face,int& index) override{
        index=0;
        if(face.find("SimHei")!=std::string::npos){   // GBK translation: bundled SimHei, else the system CJK font's Simplified Chinese face
            if(exists(data_+"/fonts/simhei.ttf"))return data_+"/fonts/simhei.ttf";
            index=2;if(exists("/system/fonts/NotoSansCJK-Regular.ttc"))return "/system/fonts/NotoSansCJK-Regular.ttc";index=0;
        }
        const bool mincho=face.find("\xE6\x98\x8E\xE6\x9C\x9D")!=std::string::npos || face.find("Mincho")!=std::string::npos;   // 明朝
        for(const std::string& p:{data_+(mincho?"/fonts/msmincho.ttc":"/fonts/msgothic.ttc"),data_+"/fonts/msgothic.ttc",data_+"/fonts/font.ttf",data_+"/fonts/font.ttc",
                                  std::string("/system/fonts/NotoSansCJK-Regular.ttc"),std::string("/system/fonts/NotoSansJP-Regular.otf"),std::string("/system/fonts/DroidSansFallback.ttf")})
            if(exists(p))return p;
        return {};
    }
};
}
std::unique_ptr<PlatformHost> make_android_host(android_app* app,const std::string& data){return std::make_unique<AndroidHost>(app,data);}
}

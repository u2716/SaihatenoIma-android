// Android host audio sink: one AAudio output stream in callback mode. The
// callback pulls the mixer's frames from a queue and pads with silence when
// the queue runs dry, so the stream keeps consuming in real time; played_frames()
// counts every frame handed to the device. (A blocking/non-blocking write
// stream stalls on devices whose AudioTrack-backed streams only start once
// their whole buffer is full, while the mixer waits for frames to be read.)
#include "winrecomp/audio.hpp"
#if defined(__ANDROID__)
#include <aaudio/AAudio.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
namespace wr {
namespace {
class AAudioSink final : public AudioSink {
    AAudioStream* stream_{};std::mutex lock_;std::deque<std::int16_t> queue_;std::atomic<std::uint64_t> played_{};
    static aaudio_data_callback_result_t pull(AAudioStream*,void* self,void* audio,int32_t frames){
        auto& s=*static_cast<AAudioSink*>(self);auto* out=static_cast<std::int16_t*>(audio);const std::size_t want=std::size_t(frames)*2;std::size_t got=0;
        {std::lock_guard g(s.lock_);got=std::min(want,s.queue_.size());std::copy_n(s.queue_.begin(),got,out);s.queue_.erase(s.queue_.begin(),s.queue_.begin()+std::ptrdiff_t(got));}
        if(got<want)std::memset(out+got,0,(want-got)*sizeof(std::int16_t));
        s.played_+=std::uint64_t(frames);return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
public:
    bool open(unsigned rate){
        AAudioStreamBuilder* b=nullptr;if(AAudio_createStreamBuilder(&b)!=AAUDIO_OK)return false;
        AAudioStreamBuilder_setDirection(b,AAUDIO_DIRECTION_OUTPUT);AAudioStreamBuilder_setSampleRate(b,int32_t(rate));
        AAudioStreamBuilder_setChannelCount(b,2);AAudioStreamBuilder_setFormat(b,AAUDIO_FORMAT_PCM_I16);
        AAudioStreamBuilder_setSharingMode(b,AAUDIO_SHARING_MODE_SHARED);AAudioStreamBuilder_setDataCallback(b,pull,this);
        const auto r=AAudioStreamBuilder_openStream(b,&stream_);AAudioStreamBuilder_delete(b);
        if(r!=AAUDIO_OK){stream_=nullptr;return false;}
        return AAudioStream_requestStart(stream_)==AAUDIO_OK;
    }
    ~AAudioSink() override{if(stream_){AAudioStream_requestStop(stream_);AAudioStream_close(stream_);}}
    std::uint64_t played_frames() override{return played_.load();}
    void write(const std::int16_t* frames,std::size_t count) override{std::lock_guard g(lock_);queue_.insert(queue_.end(),frames,frames+count*2);}
};
}
std::unique_ptr<AudioSink> make_host_audio_sink(unsigned rate){
    if(std::getenv("WINRECOMP_NO_AUDIO"))return nullptr;
    auto s=std::make_unique<AAudioSink>();if(!s->open(rate))return nullptr;return s;
}
}
#elif !defined(_WIN32)
namespace wr {
// No audio device on this host: the mixer advances on the wall clock.
std::unique_ptr<AudioSink> make_host_audio_sink(unsigned){return nullptr;}
}
#endif

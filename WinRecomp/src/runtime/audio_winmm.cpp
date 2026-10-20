// Windows host audio sink: one waveOut stream, headers recycled once played.
#include "winrecomp/audio.hpp"
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <deque>
#include <vector>
namespace wr {
namespace {
class WaveOutSink final : public AudioSink {
    HWAVEOUT out_{};
    struct Block { WAVEHDR header{};std::vector<std::int16_t> data; };
    std::deque<std::unique_ptr<Block>> queued_;
    std::uint64_t wraps_{};DWORD last_{};
    void reclaim(){while(!queued_.empty() && (queued_.front()->header.dwFlags&WHDR_DONE)){waveOutUnprepareHeader(out_,&queued_.front()->header,sizeof(WAVEHDR));queued_.pop_front();}}
public:
    bool open(unsigned rate){
        WAVEFORMATEX f{};f.wFormatTag=WAVE_FORMAT_PCM;f.nChannels=2;f.nSamplesPerSec=rate;f.wBitsPerSample=16;f.nBlockAlign=4;f.nAvgBytesPerSec=rate*4;
        return waveOutOpen(&out_,WAVE_MAPPER,&f,0,0,CALLBACK_NULL)==MMSYSERR_NOERROR;
    }
    ~WaveOutSink() override {if(out_){waveOutReset(out_);reclaim();waveOutClose(out_);}}
    std::uint64_t played_frames() override {
        MMTIME t{};t.wType=TIME_SAMPLES;if(waveOutGetPosition(out_,&t,sizeof t)!=MMSYSERR_NOERROR)return 0;
        const DWORD v=t.wType==TIME_SAMPLES?t.u.sample:t.wType==TIME_BYTES?t.u.cb/4:0;
        if(v<last_)++wraps_;last_=v;return (wraps_<<32)|v;
    }
    void write(const std::int16_t* frames,std::size_t count) override {
        reclaim();if(!count)return;
        auto b=std::make_unique<Block>();b->data.assign(frames,frames+count*2);
        b->header.lpData=reinterpret_cast<LPSTR>(b->data.data());b->header.dwBufferLength=DWORD(count*4);
        if(waveOutPrepareHeader(out_,&b->header,sizeof(WAVEHDR))!=MMSYSERR_NOERROR)return;
        if(waveOutWrite(out_,&b->header,sizeof(WAVEHDR))!=MMSYSERR_NOERROR){waveOutUnprepareHeader(out_,&b->header,sizeof(WAVEHDR));return;}
        queued_.push_back(std::move(b));
    }
};
}
std::unique_ptr<AudioSink> make_host_audio_sink(unsigned rate){
    if(std::getenv("WINRECOMP_NO_AUDIO"))return nullptr;
    auto s=std::make_unique<WaveOutSink>();if(!s->open(rate))return nullptr;return s;
}
}
#endif

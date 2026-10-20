#pragma once
#include "winrecomp/process.hpp"
#include <cstdint>
#include <memory>
namespace wr {
// Host audio output: 44.1 kHz interleaved stereo signed 16-bit. The guest
// thread mixes ahead of played_frames() and writes; implementations must not
// call back into the guest.
struct AudioSink {
    virtual ~AudioSink()=default;
    virtual std::uint64_t played_frames()=0;
    virtual void write(const std::int16_t* frames,std::size_t count)=0;
};
std::unique_ptr<AudioSink> make_host_audio_sink(unsigned rate);   // nullptr when no device
// Extra host-produced streams (movie soundtracks) mixed with the DirectSound
// buffers. push() takes interleaved stereo float frames at `rate`.
U32 audio_open_stream(Process& p,unsigned rate);
void audio_push_stream(Process& p,U32 stream,const float* frames,std::size_t count);
std::size_t audio_stream_queued(Process& p,U32 stream);
void audio_close_stream(Process& p,U32 stream);
void audio_pump(Process& p);
void install_audio(Process& p);
}

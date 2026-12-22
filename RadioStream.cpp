// RadioStream: BASS decode-only live stream injected into GTA IV Independence FM.
// BASS decodes; GTA IV performs all playback and spatial/native radio processing.
// Network stream is started on ASI load, before User Music is opened.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <unknwn.h>
#include <intrin.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdlib>
#include <cerrno>
#include <cctype>
#include <mutex>
#include <atomic>
#include "TwitchResolver.h"
#pragma comment(lib, "User32.lib")
#pragma intrinsic(_AddressOfReturnAddress)
static_assert(sizeof(void*) == 4, "Build x86");
using MakeReader = HRESULT (WINAPI*)(void*, DWORD, void**);
using ReaderOpen = HRESULT (STDMETHODCALLTYPE*)(void*, LPCWSTR);
using ReaderNext = HRESULT (STDMETHODCALLTYPE*)(void*, WORD, void**, ULONGLONG*, ULONGLONG*, DWORD*, DWORD*, WORD*);
using GetBufferAndLength = HRESULT (STDMETHODCALLTYPE*)(void*, BYTE**, DWORD*);

// BASS is used only to decode; there is no BASS_ChannelPlay.
using HSTREAM = DWORD;
using BASS_Init_t = BOOL (WINAPI*)(int,DWORD,DWORD,HWND,void*);
using BASS_StreamCreateURL_t = HSTREAM (WINAPI*)(const char*,DWORD,DWORD,void*,void*);
using BASS_ChannelGetData_t = DWORD (WINAPI*)(DWORD,void*,DWORD);
using BASS_ChannelGetInfo_t = BOOL (WINAPI*)(DWORD,void*);
using BASS_StreamFree_t = BOOL (WINAPI*)(DWORD);
using BassCancel = BOOL (WINAPI*)(void*);
using BASS_PluginLoad_t = DWORD (WINAPI*)(const char*,DWORD);
using BASS_HLS_StreamCreateURL_t = HSTREAM (WINAPI*)(const char*,DWORD,void*,void*);
struct BassInfo { DWORD freq,chans,flags,ctype,origres; void* plugin; DWORD sample; void* filename; };
static constexpr DWORD BASS_STREAM_BLOCK=0x100000;
static constexpr DWORD BASS_STREAM_DECODE=0x200000;
static constexpr DWORD BASS_SAMPLE_FLOAT=0x100;
static BASS_Init_t bassInit=nullptr;
static BASS_StreamCreateURL_t bassURL=nullptr;
static BASS_ChannelGetData_t bassData=nullptr;
static BASS_ChannelGetInfo_t bassInfo=nullptr;
static BASS_StreamFree_t bassStreamFree=nullptr;
static BASS_PluginLoad_t bassPluginLoad=nullptr;
static BASS_HLS_StreamCreateURL_t bassHlsURL=nullptr;
static HMODULE hlsLib=nullptr;
static std::string hlsPath;
static std::string moduleDir;
// A retired decoder can still be inside a synchronous call. Its stream,
// resolver and format must remain private until the call returns.
static thread_local bool sourceIsHls=false, sourceIsTwitch=false, normalizeSource=false;
static thread_local std::string sourceType, sourceInput;
static thread_local DWORD bassFreq=0,bassChans=0;
static HMODULE bassLib=nullptr;
static bool bassInitialized=false;
static thread_local HSTREAM bassStream=0;
static volatile LONG streamReady=0;
static thread_local std::string streamUrl;
static thread_local float sourceGain=1.0f;
struct Station { std::string key, name, type, url; float gain; bool normalize; };
static std::vector<Station> stations; // initialized before the graphics hook is installed
static std::string iniFile;
static bool allowHttp=false;
static volatile LONG requestedStation=-1, activeStation=-1;
static std::atomic<unsigned> requestGeneration{0};
static thread_local unsigned decoderGeneration=0;
static std::mutex requestLock;
static HANDLE stationEvent=nullptr;
static ULONGLONG lastProgress=0;
static bool retriedStall=false;
static void RequestStation(LONG index){
    std::lock_guard<std::mutex> guard(requestLock);
    const LONG pending=InterlockedCompareExchange(&requestedStation,0,0);
    if(index<0 || index==pending ||
       (pending<0 && index==InterlockedCompareExchange(&activeStation,0,0) &&
        InterlockedCompareExchange(&streamReady,0,0)))return;
    ++requestGeneration;
    retriedStall=false;
    InterlockedExchange(&requestedStation,index);
}
static void StartStream();

static constexpr DWORD pcmRate=48000;
static constexpr DWORD minInputRate=8000;
static constexpr size_t pcmFrameBytes=2*sizeof(int16_t);
static constexpr size_t pcmBytesPerSecond=pcmRate*pcmFrameBytes;
using IsPauseMenuActive = BYTE (__cdecl*)();
enum class PauseEdge { none, entered, exited };

struct LateVoiceTarget {
    uintptr_t voice=0;
    uintptr_t stream=0;
    uintptr_t dsp=0;
    uintptr_t buffer=0;
    DWORD channel=0;
};

static void SetLateMixPause(PauseEdge edge);
static void BeginLateVoiceSnapshot();
static void AddLateVoiceTarget(const LateVoiceTarget& target);
static void PublishLateVoiceSnapshot();

static uintptr_t gameBase=0;
static std::atomic<uintptr_t> nativeDecoders[8]{};
static std::atomic<unsigned> nextNativeDecoder{0};
static std::atomic<ULONGLONG> resumeTick{0};
static std::atomic<PauseEdge> pendingMixEdge{PauseEdge::none};

static uintptr_t FindNativeDecoder(const void* returnSlot){
    if(!gameBase)return 0;
    // At GTAIV.exe RVA 0x485712, the PCM reader has 44 bytes of locals/saved
    // registers and pushed 32 bytes of COM args. Its caller has a 20-byte
    // frame and called the reader with two arguments.
    constexpr size_t decoderFrame=80;
    constexpr size_t workerFrame=decoderFrame+32;
    constexpr size_t frameBytes=workerFrame+sizeof(DWORD);
    ULONG_PTR stackLow=0,stackHigh=0;
    GetCurrentThreadStackLimits(&stackLow,&stackHigh);
    const uintptr_t slot=reinterpret_cast<uintptr_t>(returnSlot);
    if(slot<stackLow || slot>=stackHigh || stackHigh-slot<frameBytes)return 0;
    DWORD stack[frameBytes/sizeof(DWORD)];
    memcpy(stack,returnSlot,sizeof(stack));
    if(stack[0]!=gameBase+0x485712)return 0;
    const uintptr_t decoder=stack[decoderFrame/4]-gameBase;
    const uintptr_t worker=stack[workerFrame/4]-gameBase;
    if((decoder!=0x48308F && decoder!=0x4830F1 && decoder!=0x483142) ||
       (worker!=0x483483 && worker!=0x4834DD))return 0;

    return stack[workerFrame/4-1]; // Saved ECX in the worker.
}

static void RememberNativeDecoder(uintptr_t decoder){
    if(!decoder)return;
    for(auto& known:nativeDecoders)
        if(known.load(std::memory_order_relaxed)==decoder)return;
    nativeDecoders[nextNativeDecoder.fetch_add(1,std::memory_order_relaxed)%8]
        .store(decoder,std::memory_order_relaxed);
}

static bool ReadGameBytes(uintptr_t address,void* out,size_t length){
    SIZE_T size=0;
    return address && ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(address),
                                       out,length,&size) && size==length;
}

template<class T>
static bool ReadGameState(uintptr_t address,T& out){
    return ReadGameBytes(address,&out,sizeof(out));
}

struct NativeVoicePool {
    uintptr_t base=0;
    std::vector<BYTE> records;
    std::vector<BYTE> flags;
};

static NativeVoicePool ReadNativeVoicePool(){
    constexpr size_t stride=0x4F0;
    uintptr_t pool=0;
    DWORD header[0x2C/sizeof(DWORD)]{};
    if(!ReadGameState(gameBase+0xD5A520,pool) || !ReadGameState(pool,header))return {};
    const DWORD count=header[0x28/4];
    if(!count || count>512)return {};
    NativeVoicePool result;
    result.base=header[0];
    result.flags.resize(count);
    result.records.resize(count*stride);
    if(!ReadGameBytes(header[1],result.flags.data(),result.flags.size()) ||
       !ReadGameBytes(header[0],result.records.data(),result.records.size()))return {};
    return result;
}

static void CollectNativeVoices(const NativeVoicePool& pool,uintptr_t stream,
                            uintptr_t leftDescriptor,uintptr_t rightDescriptor){
    constexpr size_t stride=0x4F0;
    for(size_t i=0;i<pool.flags.size();++i){
        if(pool.flags[i]&0x80)continue; // Native pool's free-slot marker.
        DWORD voice[0x13C/sizeof(DWORD)]{};
        memcpy(voice,pool.records.data()+i*stride,sizeof(voice));
        if(voice[0x10/4]!=stream)continue;
        const uintptr_t vtable=voice[0]-gameBase;
        if(vtable!=0xA78250)continue;
        DWORD dsp[0x28/sizeof(DWORD)]{};
        if(!ReadGameState(voice[0x130/4],dsp) || !dsp[0x1C/4] ||
           dsp[0x0C/4]>dsp[0x08/4])continue;
        // The software mixer reads from buffer + cursor, then advances the
        // cursor in bytes and wraps it at the end of the buffer (RVA 0x4841C0).
        const uintptr_t descriptor=voice[0x14/4];
        if(voice[0x0C/4]==pcmRate && dsp[0x08/4]==0x20000 && dsp[0x04/4]==0 &&
           dsp[0x1C/4]==voice[0x138/4] && descriptor &&
           (descriptor==leftDescriptor || descriptor==rightDescriptor)){
            AddLateVoiceTarget({pool.base+i*stride,stream,voice[0x130/4],
                                dsp[0x1C/4],descriptor==leftDescriptor?0UL:1UL});
        }

    }
}

static void RefreshLateMixVoices(){
    if(!gameBase || !nextNativeDecoder.load(std::memory_order_relaxed))return;
    DWORD count=0;
    uintptr_t streams=0;
    // The game walks this array in the update that calls the block publisher.
    if(!ReadGameState(gameBase+0xD5A468,count) || count>128 ||
       !ReadGameState(gameBase+0xD5A46C,streams) || !streams)return;
    const NativeVoicePool voices=ReadNativeVoicePool();
    BeginLateVoiceSnapshot();
    for(DWORD i=0;i<count;++i){
        // Stream entries are 0xA0 bytes. The mixer fields below come from
        // the block selection at RVA 0x492BA0 and the PCM fill at 0x492DF0.
        DWORD stream[0xA0/sizeof(DWORD)];
        if(!ReadGameState(streams+i*sizeof(stream),stream))continue;
        const uintptr_t decoder=stream[0x94/4];
        if(!decoder || !(stream[0x4C/4]&0x100))continue;
        bool matched=false;
        for(auto& known:nativeDecoders)
            if(known.load(std::memory_order_relaxed)==decoder){matched=true;break;}
        if(!matched)continue;
        const DWORD writeSlot=stream[0x58/4], publishSlot=stream[0x5C/4];
        if(writeSlot>1 || publishSlot>1)continue;
        DWORD header[0x28/sizeof(DWORD)]{};
        uintptr_t channelDescriptors[8]{};
        const uintptr_t bank=stream[0x7C/4];
        if(ReadGameState(bank,header) && header[0x24/4]==2)
            ReadGameState(header[0x14/4],channelDescriptors);
        CollectNativeVoices(voices,streams+i*sizeof(stream),channelDescriptors[0],channelDescriptors[4]);
    }
    PublishLateVoiceSnapshot();
}

static void UpdateLateMixVoices(){
    static ULONGLONG lastTick=0;
    static size_t next=0;
    static constexpr DWORD offsets[]={100,500,1500};
    const PauseEdge edge=pendingMixEdge.exchange(PauseEdge::none);
    if(edge!=PauseEdge::none)RefreshLateMixVoices();
    const ULONGLONG tick=resumeTick.load(std::memory_order_relaxed);
    if(!tick)return;
    if(tick!=lastTick){
        lastTick=tick;
        next=0;
    }
    if(next<3 && GetTickCount64()-tick>=offsets[next]){
        RefreshLateMixVoices();
        ++next;
    }
}

static void HandlePauseEdge(PauseEdge edge){
    if(edge==PauseEdge::none)return;
    SetLateMixPause(edge);

    resumeTick.store(edge==PauseEdge::exited?GetTickCount64():0,std::memory_order_relaxed);
    pendingMixEdge.store(edge);
}

static IsPauseMenuActive FindPauseQuery(HMODULE game){
    if(!game)return nullptr;
    const auto base=reinterpret_cast<const BYTE*>(game);
    const auto dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if(dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<0 || dos->e_lfanew>0x1000)return nullptr;
    const auto nt=reinterpret_cast<const IMAGE_NT_HEADERS32*>(base+dos->e_lfanew);
    if(nt->Signature!=IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
       nt->FileHeader.TimeDateStamp!=0x63D3E735 || nt->OptionalHeader.SizeOfImage<0xD60C28)return nullptr;

    // Leaf function used by IS_PAUSE_MENU_ACTIVE (0x6C4568A7) in Steam GTA IV 1.2.0.59.
    constexpr DWORD queryRva=0x7901F0;
    constexpr BYTE compareModes[]={0x83,0xF8,0x02,0x74,0x0B,0x83,0xF8,0x06,0x74,0x06,0xA0};
    constexpr BYTE returns[]={0xC3,0x32,0xC0,0xC3};
    const BYTE* query=base+queryRva;
    DWORD modeAddress=0, menuAddress=0;
    memcpy(&modeAddress,query+1,sizeof(modeAddress));
    memcpy(&menuAddress,query+16,sizeof(menuAddress));
    if(query[0]!=0xA1 || memcmp(query+5,compareModes,sizeof(compareModes)) ||
       memcmp(query+20,returns,sizeof(returns)) ||
       modeAddress!=reinterpret_cast<ULONG_PTR>(base+0xD60C24) ||
       menuAddress!=reinterpret_cast<ULONG_PTR>(base+0xD609F6))return nullptr;
    return reinterpret_cast<IsPauseMenuActive>(query);
}

class Broadcast {
public:
    static constexpr size_t startupBytes=pcmBytesPerSecond*2;
    static constexpr size_t prerollBytes=pcmBytesPerSecond*10;

private:
    static constexpr int fadeFrames=pcmRate/200; // 5 ms
    static constexpr int resumeFadeFrames=pcmRate*120/1000;
    static constexpr size_t minResumeSkipBytes=pcmBytesPerSecond/4;
    struct Cursor {
        void* reader=nullptr;
        uint64_t pos=0;
        uint64_t generation=0;
        uint64_t resumeSerial=0;
        bool primed=false;
        bool playing=false;
        int fadeLeft=0;
        int resumeFadeLeft=0;
        uint64_t fadeTailPos=0;
        bool fadeTailAvailable=false;
        int16_t last[2]{};
        int16_t fadeFrom[2]{};

        void startFade(){
            memcpy(fadeFrom,last,sizeof(last));
            fadeLeft=fadeFrames;
        }

        void render(BYTE* out,size_t len,bool hasAudio){
            if(!len)return;
            if(playing!=hasAudio){
                startFade();
                playing=hasAudio;
            }
            if(!hasAudio)memset(out,0,len);
            for(size_t offset=0;offset<len && fadeLeft>0;offset+=pcmFrameBytes){
                int16_t frame[2];
                memcpy(frame,out+offset,sizeof(frame));
                --fadeLeft;
                for(int channel=0;channel<2;++channel)
                    frame[channel]=static_cast<int16_t>(
                        (fadeFrom[channel]*fadeLeft+frame[channel]*(fadeFrames-fadeLeft))/fadeFrames);
                memcpy(out+offset,frame,sizeof(frame));
            }
            memcpy(last,out+len-pcmFrameBytes,sizeof(last));
        }
    };

    std::vector<BYTE> buf=std::vector<BYTE>(pcmBytesPerSecond*30);
    std::mutex lock;
    uint64_t end=0;
    uint64_t generation=0;
    IsPauseMenuActive pauseQuery=nullptr;
    bool paused=false;
    uint64_t resumeSerial=0;
    Cursor readers[64];
    size_t nextSlot=0;

    Cursor* find(void* reader){
        for(auto& cursor:readers)if(cursor.reader==reader)return &cursor;
        return nullptr;
    }

    PauseEdge updatePause(){
        if(!pauseQuery)return PauseEdge::none;
        const bool active=pauseQuery()!=0;
        if(active==paused)return PauseEdge::none;
        paused=active;
        if(paused)return PauseEdge::entered;
        ++resumeSerial;
        return PauseEdge::exited;
    }

    uint64_t livePosition() const {
        return end>prerollBytes?end-prerollBytes:0;
    }

    void blendResume(Cursor& cursor,BYTE* out,size_t len,uint64_t oldest){
        for(size_t offset=0;offset<len && cursor.resumeFadeLeft>0;offset+=pcmFrameBytes){
            int16_t tail[2]{};
            if(cursor.fadeTailAvailable && cursor.fadeTailPos>=oldest && cursor.fadeTailPos<end)
                memcpy(tail,buf.data()+cursor.fadeTailPos%buf.size(),sizeof(tail));
            cursor.fadeTailPos+=pcmFrameBytes;
            int16_t next[2];
            memcpy(next,out+offset,sizeof(next));
            const int remaining=--cursor.resumeFadeLeft;
            for(int channel=0;channel<2;++channel)
                next[channel]=static_cast<int16_t>(
                    (tail[channel]*remaining+next[channel]*(resumeFadeFrames-remaining))/resumeFadeFrames);
            memcpy(out+offset,next,sizeof(next));
        }
    }

public:
    struct ReadResult {
        size_t bytes=0;
        bool resynced=false;
        bool underrun=false;
        bool resumed=false;
        bool afterPause=false;
        uint64_t skippedBytes=0;
        uint64_t bufferedAheadBytes=0;
        PauseEdge pauseEdge=PauseEdge::none;
    };

    struct MixCursor {
        uint64_t pos=0;
        uint64_t generation=0;
        size_t fade=0;
        bool started=false;
        uint64_t missedFrames=0;
    };

    struct MixAnchor {
        uint64_t pos=0;
        uint64_t generation=0;
        bool ready=false;
    };

    size_t readMixChannel(MixCursor& cursor,MixAnchor& anchor,DWORD channel,BYTE* out,size_t bytes){
        if(channel>1 || bytes%sizeof(int16_t))return 0;
        std::unique_lock<std::mutex> guard(lock,std::try_to_lock);
        if(!guard){
            // The mixer owns the cursor under lateLock even when PCM is busy.
            cursor.missedFrames+=bytes/sizeof(int16_t);
            return 0;
        }
        constexpr size_t lead=pcmBytesPerSecond/2;
        constexpr size_t fadeLength=pcmRate/10;
        const uint64_t oldest=end>buf.size()?end-buf.size():0;
        if(!anchor.ready || anchor.generation!=generation || anchor.pos<oldest){
            if(end<lead)return 0;
            anchor={end-lead,generation,true};
        }
        const uint64_t missed=cursor.missedFrames;
        cursor.missedFrames=0;
        const bool restarted=cursor.started && (cursor.generation!=generation || cursor.pos<oldest);
        if(!cursor.started || restarted)
            cursor={anchor.pos,generation,fadeLength,true};
        // Catch up only on contention. A real underrun must resume at the next
        // available frame, without skipping future audio or restarting the fade.
        if(missed && !restarted){
            const auto skip=std::min<uint64_t>(missed,(end-cursor.pos)/pcmFrameBytes);
            cursor.pos+=skip*pcmFrameBytes;
            cursor.fade-=static_cast<size_t>(std::min<uint64_t>(skip,cursor.fade));
        }
        const size_t frames=static_cast<size_t>(std::min<uint64_t>(
            bytes/sizeof(int16_t),(end-cursor.pos)/pcmFrameBytes));
        size_t at=static_cast<size_t>(cursor.pos%buf.size());
        for(size_t i=0;i<frames;++i){
            int16_t sample;
            memcpy(&sample,buf.data()+at+channel*sizeof(sample),sizeof(sample));
            if(cursor.fade){
                --cursor.fade;
                sample=static_cast<int16_t>(sample*static_cast<int>(fadeLength-cursor.fade)/static_cast<int>(fadeLength));
            }
            memcpy(out+i*sizeof(sample),&sample,sizeof(sample));
            at+=pcmFrameBytes;
            if(at==buf.size())at=0;
        }
        cursor.pos+=frames*pcmFrameBytes;
        return frames*sizeof(int16_t);
    }

    void setPauseQuery(IsPauseMenuActive query){
        std::lock_guard<std::mutex> guard(lock);
        pauseQuery=query;
    }

    PauseEdge pollPause(){
        std::lock_guard<std::mutex> guard(lock);
        return updatePause();
    }

    void reset(){
        std::lock_guard<std::mutex> guard(lock);
        ++generation;
        end=0;
    }

    void registerReader(void* reader,bool userMusic){
        std::lock_guard<std::mutex> guard(lock);
        Cursor* cursor=find(reader);
        if(cursor){
            if(!userMusic)*cursor={};
            return;
        }
        if(!userMusic)return;
        cursor=find(nullptr);
        if(!cursor)cursor=&readers[nextSlot++%64];
        *cursor={};
        cursor->reader=reader;
        cursor->pos=livePosition();
        cursor->generation=generation;
        cursor->resumeSerial=resumeSerial;
    }

    size_t put(const BYTE* p,size_t len){
        std::lock_guard<std::mutex> guard(lock);
        const uint64_t newEnd=end+len;
        if(len>buf.size()){p+=len-buf.size();len=buf.size();}
        size_t at=static_cast<size_t>((newEnd-len)%buf.size());
        size_t first=std::min(len,buf.size()-at);
        memcpy(buf.data()+at,p,first);
        if(len>first)memcpy(buf.data(),p+first,len-first);
        end=newEnd;
        return static_cast<size_t>(std::min<uint64_t>(end,buf.size()));
    }

    bool read(void* reader,BYTE* out,size_t len,ReadResult& result){
        std::lock_guard<std::mutex> guard(lock);
        Cursor* cursor=find(reader);
        if(!cursor)return false;

        result.pauseEdge=updatePause();
        if(paused){
            cursor->render(out,len,false);
            return true;
        }

        const uint64_t oldest=end>buf.size()?end-buf.size():0;
        result.afterPause=cursor->resumeSerial!=resumeSerial;
        if(cursor->generation!=generation){
            cursor->pos=livePosition();
            cursor->generation=generation;
            cursor->primed=false;
            cursor->resumeFadeLeft=0;
            cursor->startFade();
            result.resynced=true;
        }
        const bool overwritten=cursor->pos<oldest;
        if(result.afterPause || overwritten){
            // Use the same live offset that a newly opened reader starts from.
            const uint64_t target=livePosition();
            if(target>cursor->pos && (overwritten || target-cursor->pos>=minResumeSkipBytes)){
                result.skippedBytes=target-cursor->pos;
                if(result.afterPause){
                    cursor->fadeTailPos=cursor->pos;
                    cursor->fadeTailAvailable=!overwritten && cursor->playing;
                    cursor->resumeFadeLeft=resumeFadeFrames;
                }else{
                    cursor->resumeFadeLeft=0;
                }
                if(!result.afterPause || !cursor->fadeTailAvailable)cursor->startFade();
                cursor->pos=target;
                result.resynced=true;
            }
            cursor->resumeSerial=resumeSerial;
        }
        result.bufferedAheadBytes=end-cursor->pos;
        if(result.bufferedAheadBytes>=startupBytes)cursor->primed=true;
        const size_t n=cursor->primed?static_cast<size_t>(std::min<uint64_t>(len,result.bufferedAheadBytes)):0;
        if(n){
            result.resumed=!cursor->playing;
            const size_t at=static_cast<size_t>(cursor->pos%buf.size());
            const size_t first=std::min(n,buf.size()-at);
            memcpy(out,buf.data()+at,first);
            if(n>first)memcpy(out+first,buf.data(),n-first);
            blendResume(*cursor,out,n,oldest);
            cursor->pos+=n;
            cursor->render(out,n,true);
        }
        if(n<len){
            result.underrun=cursor->primed;
            cursor->primed=false;
            cursor->fadeTailAvailable=false;
            cursor->render(out+n,len-n,false);
        }
        result.bytes=n;
        return true;
    }
};
static Broadcast pcmBus;

// Page permissions are shared by slots on the same page. Serialize our
// updates and stop further installations if restoring a page ever fails.
static std::mutex patchLock;
static bool patchFault=false;
static void RestoreProtection(void* address,size_t length,DWORD protection){
    DWORD ignored=0;
    if(VirtualProtect(address,length,protection,&ignored))return;
    if(VirtualProtect(address,length,protection,&ignored))return;
    patchFault=true;
    OutputDebugStringA("RadioStream: failed to restore page protection. Further changes disabled.");
}

namespace {
constexpr uintptr_t mixerRva=0x4841C0;
constexpr size_t mixerSize=0x36C;
constexpr uintptr_t firstCopyRva=0x4843AC;
constexpr uintptr_t secondCopyRva=0x4843CB;
constexpr uintptr_t mixerBridgeRva=0x484541;
constexpr uintptr_t nativeCopyRva=0x9F9670;
constexpr size_t monoRingSize=0x20000;
constexpr size_t maxLateVoices=8;
using NativeCopy=void* (__cdecl*)(void*,const void*,size_t);

struct LateVoice {
    LateVoiceTarget target;
    Broadcast::MixCursor cursor;
};

static NativeCopy mixOriginalCopy=nullptr;
static bool lateMixInstalled=false,lateInstallAttempted=false;
static std::mutex lateLock;
static std::atomic<bool> latePaused{false},lateArmed{false};
static std::atomic<DWORD> latePauseSerial{0};
static DWORD lateAppliedSerial=0;
static LateVoice lateVoices[maxLateVoices]{};
static LateVoiceTarget lateSnapshot[maxLateVoices]{};
static size_t lateSnapshotCount=0;
static Broadcast::MixAnchor lateAnchor;

static void* __cdecl CopyMixerPcm(void* dst,const void* src,size_t len){
    if(!lateArmed.load(std::memory_order_relaxed) || latePaused.load(std::memory_order_relaxed) ||
       !len || len%sizeof(int16_t) || len>monoRingSize)
        return mixOriginalCopy(dst,src,len);

    std::unique_lock<std::mutex> guard(lateLock,std::try_to_lock);
    if(!guard)return mixOriginalCopy(dst,src,len);
    const DWORD serial=latePauseSerial.load(std::memory_order_relaxed);
    if(serial!=lateAppliedSerial){
        lateAppliedSerial=serial;
        lateAnchor={};
        for(auto& voice:lateVoices)voice.cursor={};
    }
    const uintptr_t input=reinterpret_cast<uintptr_t>(src);
    for(auto& voice:lateVoices){
        const auto& target=voice.target;
        if(!target.buffer || input<target.buffer || input-target.buffer>monoRingSize-len)continue;
        DWORD snapshot[0x13C/sizeof(DWORD)]{};
        if(!ReadGameState(target.voice,snapshot) || snapshot[0]!=gameBase+0xA78250 ||
           snapshot[0x10/4]!=target.stream || snapshot[0x130/4]!=target.dsp ||
           snapshot[0x138/4]!=target.buffer)break;
        BYTE* pcm=static_cast<BYTE*>(dst);
        const size_t copied=pcmBus.readMixChannel(voice.cursor,lateAnchor,target.channel,pcm,len);
        if(copied<len)memset(pcm+copied,0,len-copied);
        return dst;
    }
    return mixOriginalCopy(dst,src,len);
}

static DWORD RelativeBranch(uintptr_t instruction,uintptr_t target){
    return static_cast<DWORD>(target-instruction-5);
}

static bool MatchesNativeMixer(const BYTE* mixer){
    // The bytes of the supported executable's mixer, excluding image relocations.
    constexpr size_t relocations[]={0x25,0x2E,0x50,0x64,0xA3,0x1E7,0x206,0x238,
                                     0x24E,0x261,0x288,0x2A3,0x2AB,0x2DF};
    BYTE normalized[mixerSize];
    memcpy(normalized,mixer,sizeof(normalized));
    for(size_t offset:relocations)memset(normalized+offset,0,sizeof(DWORD));
    uint32_t hash=2166136261U;
    for(BYTE value:normalized)hash=(hash^value)*16777619U;
    return hash==0xD9BA2062;
}

static bool CanPatchMixerCopies(){
    if(!gameBase)return false;
    constexpr BYTE padding[]={0xCC,0xCC,0xCC,0xCC,0xCC};
    return !memcmp(reinterpret_cast<const void*>(gameBase+mixerBridgeRva),padding,sizeof(padding)) &&
           MatchesNativeMixer(reinterpret_cast<const BYTE*>(gameBase+mixerRva));
}

static bool InstallLateMixer(){
    std::lock_guard<std::mutex> guard(patchLock);
    if(patchFault || !CanPatchMixerCopies())return false;
    auto* first=reinterpret_cast<BYTE*>(gameBase+firstCopyRva);
    auto* second=reinterpret_cast<BYTE*>(gameBase+secondCopyRva);
    auto* bridge=reinterpret_cast<BYTE*>(gameBase+mixerBridgeRva);
    constexpr size_t patchSpan=mixerBridgeRva-firstCopyRva+5;
    static_assert(firstCopyRva/4096==(mixerBridgeRva+4)/4096);
    const DWORD firstOriginal=RelativeBranch(firstCopyRva,nativeCopyRva);
    const DWORD firstNew=RelativeBranch(firstCopyRva,mixerBridgeRva);
    const DWORD secondOriginal=RelativeBranch(secondCopyRva,nativeCopyRva);
    const DWORD secondNew=RelativeBranch(secondCopyRva,mixerBridgeRva);
    static_assert(firstCopyRva%sizeof(LONG)==0 && (secondCopyRva+1)%sizeof(LONG)==0);
    if((firstOriginal^firstNew)&0xFF000000)return false;

    DWORD old=0;
    if(!VirtualProtect(first,patchSpan,PAGE_EXECUTE_READWRITE,&old))return false;
    mixOriginalCopy=reinterpret_cast<NativeCopy>(gameBase+nativeCopyRva);
    bridge[0]=0xE9;
    const DWORD jump=RelativeBranch(reinterpret_cast<uintptr_t>(bridge),reinterpret_cast<uintptr_t>(&CopyMixerPcm));
    memcpy(bridge+1,&jump,sizeof(jump));
    const LONG oldWord=static_cast<LONG>((firstOriginal<<8)|0xE8);
    const LONG newWord=static_cast<LONG>((firstNew<<8)|0xE8);
    auto* firstWord=reinterpret_cast<volatile LONG*>(first);
    auto* secondOperand=reinterpret_cast<volatile LONG*>(second+1);
    bool installed=false;
    bool published=false;
    if(FlushInstructionCache(GetCurrentProcess(),bridge,5) &&
       InterlockedCompareExchange(firstWord,newWord,oldWord)==oldWord){
        published=true;
        // The first CALL's high displacement byte is preserved. Its remaining
        // bytes and the second CALL's full displacement are aligned stores.
        installed=InterlockedCompareExchange(secondOperand,static_cast<LONG>(secondNew),
                                              static_cast<LONG>(secondOriginal))==static_cast<LONG>(secondOriginal);
        if(!installed)InterlockedCompareExchange(firstWord,oldWord,newWord);
    }
    // A published bridge may still have an in-flight caller after rollback.
    if(!published && bridge[0]==0xE9 && !memcmp(bridge+1,&jump,sizeof(jump)))memset(bridge,0xCC,5);
    if(!FlushInstructionCache(GetCurrentProcess(),first,patchSpan)){
        patchFault=true;
        OutputDebugStringA("RadioStream: mixer instruction cache flush failed.");
    }
    RestoreProtection(first,patchSpan,old);
    return installed;
}
}

static void SetLateMixPause(PauseEdge edge){
    if(edge==PauseEdge::entered)latePaused.store(true,std::memory_order_relaxed);
    else{
        latePauseSerial.fetch_add(1,std::memory_order_relaxed);
        latePaused.store(false,std::memory_order_relaxed);
    }
}

static void BeginLateVoiceSnapshot(){lateSnapshotCount=0;}

static void AddLateVoiceTarget(const LateVoiceTarget& target){
    if(lateSnapshotCount<maxLateVoices)lateSnapshot[lateSnapshotCount++]=target;
}

static void PublishLateVoiceSnapshot(){
    if(!lateMixInstalled && lateSnapshotCount && !lateInstallAttempted){
        lateInstallAttempted=true;
        lateMixInstalled=InstallLateMixer();

    }
    if(!lateMixInstalled)return;
    {
        std::lock_guard<std::mutex> guard(lateLock);
        LateVoice replacement[maxLateVoices]{};
        for(size_t i=0;i<lateSnapshotCount;++i){
            replacement[i].target=lateSnapshot[i];
            for(const auto& current:lateVoices)
                if(current.target.dsp==lateSnapshot[i].dsp && current.target.buffer==lateSnapshot[i].buffer){
                    replacement[i].cursor=current.cursor;
                    break;
                }
        }
        std::copy_n(replacement,maxLateVoices,lateVoices);
        lateArmed.store(lateSnapshotCount!=0,std::memory_order_relaxed);
    }

}
static bool IsHlsUrl(const std::string& url){
    // Accept .m3u8 followed by a query/fragment; do not match arbitrary text.
    size_t end=url.find_first_of("?#");
    std::string path=url.substr(0,end);
    if(path.size()<5)return false;
    std::string ext=path.substr(path.size()-5);
    for(char& c:ext)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext==".m3u8";
}
static bool IsTwitchType(const std::string& type){
    return type=="TwitchLive" || type=="Twitch" || type=="twitch";
}

static bool StationChanged(LONG current){
    return current>=0 && decoderGeneration!=requestGeneration.load();
}

// Treat INI entries and resolved playlists as untrusted network inputs.
// In particular, never pass quotes, whitespace or a local path to a helper.
static bool ValidStreamUrl(const std::string& url,bool httpsOnly,bool twitchVariant=false){
    if(url.empty() || url.size()>16384 ||
       std::any_of(url.begin(),url.end(),[](unsigned char c){
           return c<=0x20 || c>=0x7f || c=='"' || c=='\\';
       }))return false;
    const std::wstring wide(url.begin(),url.end());
    URL_COMPONENTS parts{};
    parts.dwStructSize=sizeof(parts);
    parts.dwHostNameLength=parts.dwUserNameLength=parts.dwPasswordLength=DWORD(-1);
    if(!WinHttpCrackUrl(wide.c_str(),0,0,&parts) || !parts.dwHostNameLength ||
       parts.dwUserNameLength || parts.dwPasswordLength || !parts.nPort)return false;
    if(parts.nScheme!=INTERNET_SCHEME_HTTPS && (httpsOnly || parts.nScheme!=INTERNET_SCHEME_HTTP))
        return false;
    const auto start=url.find("://");
    if(start==std::string::npos || (start!=4 && start!=5))return false;
    const auto end=url.find_first_of("/?#",start+3);
    if(url.find('@',start+3)<end || end==start+3)return false;
    if(!twitchVariant)return true;
    if(parts.nScheme!=INTERNET_SCHEME_HTTPS || parts.nPort!=443 || !parts.lpszHostName)return false;
    std::wstring_view host(parts.lpszHostName,parts.dwHostNameLength);
    if(host.size()>253 || host.front()==L'.' || host.find(L"..")!=host.npos ||
       host.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.")!=host.npos)
        return false;
    for(const std::wstring_view domain:{L"ttvnw.net",L"twitch.tv",L"twitchcdn.net",L"live-video.net"}){
        if(host.size()<domain.size())continue;
        const auto offset=host.size()-domain.size();
        if((!offset || host[offset-1]==L'.') && !_wcsnicmp(host.data()+offset,domain.data(),domain.size()))return true;
    }
    return false;
}

static std::string LocalHelper(const char* name){
    const auto path=moduleDir+"\\"+name;
    const DWORD attrs=GetFileAttributesA(path.c_str());
    if(attrs==INVALID_FILE_ATTRIBUTES || (attrs&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))
        return {};
    return path;
}

// Children write results only to a pipe. Their stderr may contain signed stream URLs.
class ChildOutput {
    HANDLE readPipe=nullptr, process=nullptr;

public:
    ChildOutput()=default;
    ChildOutput(const ChildOutput&)=delete;
    ChildOutput& operator=(const ChildOutput&)=delete;
    ~ChildOutput(){Close();}
    bool Active() const {return process!=nullptr;}

    bool Start(const std::string& exe,const std::string& args){
        Close();
        if(exe.empty())return false;
        SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
        HANDLE writePipe=nullptr;
        if(!CreatePipe(&readPipe,&writePipe,&sa,0))return false;
        HANDLE nul=CreateFileA("NUL",GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,
                               &sa,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        BOOL launched=FALSE;
        PROCESS_INFORMATION pi{};
        if(nul!=INVALID_HANDLE_VALUE && SetHandleInformation(readPipe,HANDLE_FLAG_INHERIT,0)){
            STARTUPINFOEXA startup{};
            auto& si=startup.StartupInfo;
            si.cb=sizeof(startup);
            si.dwFlags=STARTF_USESTDHANDLES;
            si.hStdInput=nul;
            si.hStdError=nul;
            si.hStdOutput=writePipe;
            std::string command="\""+exe+"\" "+args;
            // Inherit only stdout and NUL, never arbitrary game or plugin handles.
            HANDLE allowed[]={writePipe,nul};
            SIZE_T size=0;
            InitializeProcThreadAttributeList(nullptr,1,0,&size);
            std::vector<BYTE> storage(size);
            startup.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
            if(size && InitializeProcThreadAttributeList(startup.lpAttributeList,1,0,&size)){
                if(UpdateProcThreadAttribute(startup.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                             allowed,sizeof(allowed),nullptr,nullptr)){
                    launched=CreateProcessA(exe.c_str(),command.data(),nullptr,nullptr,TRUE,
                        CREATE_NO_WINDOW|EXTENDED_STARTUPINFO_PRESENT,nullptr,moduleDir.c_str(),&si,&pi);
                }
                DeleteProcThreadAttributeList(startup.lpAttributeList);
            }
        }
        CloseHandle(writePipe);
        if(nul!=INVALID_HANDLE_VALUE)CloseHandle(nul);
        if(!launched){Close();return false;}
        CloseHandle(pi.hThread);
        process=pi.hProcess;
        return true;
    }

    DWORD Read(void* dst,DWORD capacity,DWORD alignment=1){
        DWORD available=0;
        if(!PeekNamedPipe(readPipe,nullptr,0,nullptr,&available,nullptr))return DWORD(-1);
        DWORD bytes=std::min(available,capacity);
        bytes-=bytes%alignment;
        if(!bytes)return Finished()?DWORD(-1):0;
        DWORD got=0;
        return ReadFile(readPipe,dst,bytes,&got,nullptr)?got:DWORD(-1);
    }

    bool Finished() const {return WaitForSingleObject(process,0)==WAIT_OBJECT_0;}
    bool Succeeded() const {
        DWORD rc=1;
        return Finished() && GetExitCodeProcess(process,&rc) && rc==0;
    }

    void Close(){
        if(process){
            if(!Finished() && TerminateProcess(process,1))WaitForSingleObject(process,500);
            CloseHandle(process);
            process=nullptr;
        }
        if(readPipe){CloseHandle(readPipe);readPipe=nullptr;}
    }
};

static bool ResolveSource(LONG selected=-1){
    const auto& type=sourceType;
    streamUrl.clear();
    if(type=="Direct" || type=="direct" || type.empty() ||
       type=="HLS" || type=="hls" || type=="DirectHLS"){
        if(!ValidStreamUrl(sourceInput,!allowHttp))return false;
        streamUrl=sourceInput;
        sourceIsHls=(type=="HLS" || type=="hls" || type=="DirectHLS" || IsHlsUrl(streamUrl));
        return !streamUrl.empty();
    }
    if(!IsTwitchType(type))return false;

    const std::string prefix="https://www.twitch.tv/";
    if(sourceInput.compare(0,prefix.size(),prefix) || sourceInput.size()<=prefix.size() ||
       sourceInput.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_",prefix.size())!=std::string::npos)
        return false;

    streamUrl=twitch::Resolve(sourceInput.substr(prefix.size()),selected,StationChanged);
    if(ValidStreamUrl(streamUrl,true,true)){
        sourceIsHls=true;
        return true;
    }
    if(StationChanged(selected))return false;

    ChildOutput resolver;
    if(!resolver.Start(LocalHelper("yt-dlp.exe"),
        "--ignore-config --no-playlist --no-warnings --socket-timeout 6 --retries 1 "
        "--extractor-retries 1 -f \"bestaudio[protocol^=m3u8]/best[protocol^=m3u8]\" -g -- \""+sourceInput+"\""))
        return false;

    std::string result;
    const ULONGLONG deadline=GetTickCount64()+20000;
    for(;;){
        if(StationChanged(selected) || GetTickCount64()>=deadline)return false;
        char chunk[4096];
        const DWORD got=resolver.Read(chunk,sizeof(chunk));
        if(got==DWORD(-1))break;
        if(!got){Sleep(20);continue;}
        if(result.size()+got>16384)return false;
        result.append(chunk,got);
    }
    // A child can close stdout just before Windows reports its exit code.
    while(!resolver.Finished() && GetTickCount64()<deadline && !StationChanged(selected))Sleep(10);
    if(!resolver.Succeeded() || StationChanged(selected))return false;
    const std::string url=result.substr(0,result.find_first_of("\r\n"));
    if(!ValidStreamUrl(url,true,true))return false;
    streamUrl=url;
    sourceIsHls=true;
    return true;
}

static bool OpenFfmpeg(ChildOutput& decoder,const std::string& exe){
    if(exe.empty() || !ValidStreamUrl(streamUrl,true,sourceIsTwitch))return false;
    if(!decoder.Start(exe,"-hide_banner -nostdin -loglevel error -rw_timeout 8000000 "
                          "-tls_verify 1 -protocol_whitelist https,tls,tcp,crypto "
                          "-reconnect 1 -reconnect_streamed 1 -reconnect_on_network_error 1 "
                          "-reconnect_on_http_error 429,5xx -reconnect_delay_max 3 "
                          "-i \""+streamUrl+"\" -map 0:a:0 -vn -ac 2 -ar 48000 -c:a pcm_f32le -f f32le pipe:1"))
        return false;
    bassFreq=pcmRate;
    bassChans=2;
    return true;
}

// The timer exists only during synchronous open. Drain it before reusing the
// request address, including when a station was changed twice during open.
class PendingOpen {
    BassCancel cancel;
    unsigned generation;
    ULONGLONG deadline=GetTickCount64()+30000;
    PTP_TIMER timer=nullptr;
    std::atomic_flag cancelling=ATOMIC_FLAG_INIT;
    static void CALLBACK Check(PTP_CALLBACK_INSTANCE,void* context,PTP_TIMER){
        auto& self=*static_cast<PendingOpen*>(context);
        if(self.generation==requestGeneration.load() && GetTickCount64()<self.deadline)return;
        if(!self.cancelling.test_and_set() && !self.cancel(context))self.cancelling.clear();
    }
public:
    PendingOpen(BassCancel fn,unsigned id):cancel(fn),generation(id){
        if(!cancel)return;
        timer=CreateThreadpoolTimer(Check,this,nullptr);
        if(!timer)return;
        FILETIME due{static_cast<DWORD>(-1000000),MAXDWORD}; // relative 100 ms
        SetThreadpoolTimer(timer,&due,100,0);
    }
    ~PendingOpen(){
        if(!timer)return;
        SetThreadpoolTimer(timer,nullptr,0,0);
        WaitForThreadpoolTimerCallbacks(timer,TRUE);
        CloseThreadpoolTimer(timer);
    }
};

static bool InitializeBass(){
    static std::mutex initLock;
    std::lock_guard<std::mutex> guard(initLock);
    if(bassInitialized)return true;
    constexpr DWORD search=LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32;
    if(!bassLib)bassLib=LoadLibraryExA((moduleDir+"\\bass.dll").c_str(),nullptr,search);
    if(!bassLib){return false;}
    bassInit=reinterpret_cast<BASS_Init_t>(GetProcAddress(bassLib,"BASS_Init"));
    bassURL=reinterpret_cast<BASS_StreamCreateURL_t>(GetProcAddress(bassLib,"BASS_StreamCreateURL"));
    bassData=reinterpret_cast<BASS_ChannelGetData_t>(GetProcAddress(bassLib,"BASS_ChannelGetData"));
    bassInfo=reinterpret_cast<BASS_ChannelGetInfo_t>(GetProcAddress(bassLib,"BASS_ChannelGetInfo"));
    bassStreamFree=reinterpret_cast<BASS_StreamFree_t>(GetProcAddress(bassLib,"BASS_StreamFree"));
    bassPluginLoad=reinterpret_cast<BASS_PluginLoad_t>(GetProcAddress(bassLib,"BASS_PluginLoad"));
    if(!bassInit||!bassURL||!bassData||!bassInfo||!bassStreamFree){return false;}
    if(!bassInit(0,48000,0,nullptr,nullptr))return false;
    if(bassPluginLoad){
        hlsPath=moduleDir+"\\basshls.dll";
        std::string aac=moduleDir+"\\bass_aac.dll";
        bassPluginLoad(hlsPath.c_str(),0);
        hlsLib=LoadLibraryExA(hlsPath.c_str(),nullptr,search);
        if(hlsLib)bassHlsURL=reinterpret_cast<BASS_HLS_StreamCreateURL_t>(GetProcAddress(hlsLib,"BASS_HLS_StreamCreateURL"));
        bassPluginLoad(aac.c_str(),0);
    }
    bassInitialized=true;
    return true;
}

static bool LoadBass(unsigned generation=requestGeneration.load()){
    if(!InitializeBass() || (sourceIsHls && !bassHlsURL))return false;
    const auto setDevice=reinterpret_cast<BOOL (WINAPI*)(DWORD)>(GetProcAddress(bassLib,"BASS_SetDevice"));
    if(!setDevice || !setDevice(0) || generation!=requestGeneration.load())return false;
    {
        PendingOpen pending(reinterpret_cast<BassCancel>(GetProcAddress(bassLib,"BASS_StreamCancel")),generation);
        constexpr DWORD flags=BASS_STREAM_DECODE|BASS_SAMPLE_FLOAT;
        bassStream=sourceIsHls?bassHlsURL(streamUrl.c_str(),flags,nullptr,&pending)
                              :bassURL(streamUrl.c_str(),0,BASS_STREAM_BLOCK|flags,nullptr,&pending);
    }
    if(!bassStream){return false;}
    if(generation!=requestGeneration.load()){bassStreamFree(bassStream);bassStream=0;return false;}
    BassInfo ci{};
    if(!bassInfo(bassStream,&ci) || (ci.chans!=1 && ci.chans!=2) || ci.freq<minInputRate || ci.freq>96000){bassStreamFree(bassStream);bassStream=0;return false;}
    bassFreq=ci.freq; bassChans=ci.chans;

    return true;
}
// Enumeration uses the Windows INI API, including section names.
static void LoadStations(){
    allowHttp=GetPrivateProfileIntA("RadioStream","AllowHttp",0,iniFile.c_str())==1;
    std::vector<char> sections(65536,0);
    GetPrivateProfileSectionNamesA(sections.data(),static_cast<DWORD>(sections.size()),iniFile.c_str());
    for(const char* p=sections.data();*p;p+=strlen(p)+1){
        if(_strnicmp(p,"Source.",7) || !p[7])continue;
        char name[256]{},type[64]{},url[2048]{},gain[64]{};
        GetPrivateProfileStringA(p,"Name",p+7,name,sizeof(name),iniFile.c_str());
        GetPrivateProfileStringA(p,"Type","Direct",type,sizeof(type),iniFile.c_str());
        if(GetPrivateProfileStringA(p,"URL","",url,sizeof(url),iniFile.c_str())>=sizeof(url)-1)continue;
        GetPrivateProfileStringA(p,"Volume","1.0",gain,sizeof(gain),iniFile.c_str());
        if(GetPrivateProfileIntA(p,"Enabled",1,iniFile.c_str())==0 || !*url)continue;
        if(!ValidStreamUrl(url,IsTwitchType(type) || !allowHttp))continue;
        char* tail=nullptr;errno=0;float vol=strtof(gain,&tail);
        if(errno==ERANGE || tail==gain || *tail || !std::isfinite(vol) || vol<0 || vol>4)vol=1.f;
        const bool normalize=GetPrivateProfileIntA(p,"Normalize",IsTwitchType(type)?1:0,iniFile.c_str())!=0;
        stations.push_back({p+7,name,type,url,vol,normalize});
    }
}
static void SetSource(int i){
    const Station& s=stations.at(static_cast<size_t>(i));
    sourceType=s.type;sourceInput=s.url;sourceGain=s.gain;
    sourceIsTwitch=IsTwitchType(sourceType);
    normalizeSource=s.normalize;

}
// INI station names are UTF-8 bytes. GDI draws station labels as UTF-16.
static std::wstring Utf8ToWide(const std::string& text){
    if(text.empty())return std::wstring();
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),static_cast<int>(text.size()),nullptr,0);
    if(!n){ // Older ANSI/CP1251 INI: use the active Windows codepage.
        n=MultiByteToWideChar(CP_ACP,0,text.data(),static_cast<int>(text.size()),nullptr,0);
        if(!n)return L"?";
        std::wstring w(static_cast<size_t>(n),L'\0');
        MultiByteToWideChar(CP_ACP,0,text.data(),static_cast<int>(text.size()),&w[0],n);
        return w;
    }
    std::wstring w(static_cast<size_t>(n),L'\0');
    MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),static_cast<int>(text.size()),&w[0],n);
    return w;
}

static DWORD WINAPI PauseWorker(void*){
    for(;;){
        HandlePauseEdge(pcmBus.pollPause());
        UpdateLateMixVoices();
        Sleep(25);
    }
}
class Resampler {
    // Source position relative to the current block, in units of 1/pcmRate.
    static constexpr int denominator=static_cast<int>(pcmRate);
    int phase=0;
    float previous[2]{};

public:
    size_t convert(const float* src,int frames,int rate,int channels,float gain,int16_t* dst,bool limit=false){
        const int end=(frames-1)*denominator;
        size_t written=0;
        for(;phase<end;phase+=rate){
            const int index=phase<0?-1:phase/denominator;
            const float fraction=static_cast<float>(phase-index*denominator)/denominator;
            for(int channel=0;channel<2;++channel){
                const int inputChannel=channels==1?0:channel;
                const float left=index<0?previous[channel]:src[index*channels+inputChannel];
                const float right=src[(index+1)*channels+inputChannel];
                float level=(left+(right-left)*fraction)*gain;
                if(!std::isfinite(level))level=0;
                if(limit && std::abs(level)>0.85f){
                    const float excess=std::abs(level)-0.85f;
                    level=std::copysign(0.85f+0.14f*(excess/(excess+0.14f)),level);
                }
                const float scaled=level*32767.0f;
                dst[written*2+channel]=static_cast<int16_t>(std::max(-32768.0f,std::min(32767.0f,scaled)));
            }
            ++written;
        }
        previous[0]=src[(frames-1)*channels];
        previous[1]=src[frames*channels-1];
        phase-=frames*denominator;
        return written;
    }
};

class StreamLeveler {
    static constexpr float targetRms=0.178f; // About -15 dBFS, close to the radio sources measured at the decoder.
    static constexpr float maxBoost=4.0f;   // About +12 dB.
    float power=0, boost=1;

public:
    float Gain(const float* samples,size_t count,float seconds,float volume){
        double sum=0;
        for(size_t i=0;i<count;++i){
            const float sample=samples[i]*volume;
            if(std::isfinite(sample))sum+=static_cast<double>(sample)*sample;
        }
        const float mean=static_cast<float>(sum/count);
        // Ignore silence and very low background noise so the gain does not ramp up between sounds.
        if(mean>=0.0001f)power+= (mean-power)*(power?1.0f-std::exp(-seconds/2.0f):1.0f);
        const float wanted=mean>=0.0001f?std::clamp(targetRms/std::sqrt(power),1.0f,maxBoost):1.0f;
        const float time=wanted>boost?1.2f:0.25f;
        boost+=(wanted-boost)*(1.0f-std::exp(-seconds/time));
        return volume*boost;
    }
};

static void DecodeStation(LONG selected){
    constexpr int blockFrames=4096;
    constexpr int maxUpsample=pcmRate/minInputRate;
    std::vector<float> src(blockFrames*2);
    std::vector<int16_t> dst(blockFrames*maxUpsample*2);
    Resampler resampler;
    StreamLeveler leveler;
    ChildOutput ffmpeg;
    bool preferFfmpeg=false;
    DWORD retryMs=1000;
    ULONGLONG retryAt=0;
    uint64_t decodedFrames=0;
    ULONGLONG noDataSince=0;
    ULONGLONG paceStart=0;
    uint64_t pacedFrames=0;
    const unsigned generation=decoderGeneration;
    SetSource(selected);
    {
        static std::mutex saveLock;
        std::lock_guard<std::mutex> guard(saveLock);
        if(StationChanged(selected))return;
        WritePrivateProfileStringA("RadioStream","ActiveSource",stations[selected].key.c_str(),iniFile.c_str());
    }
    while(!StationChanged(selected)){
        if(!bassStream && !ffmpeg.Active()){
            if(GetTickCount64()<retryAt){Sleep(40);continue;}
            if(ResolveSource(selected) && !StationChanged(selected)){
                const std::string ffmpegExe=sourceIsTwitch?LocalHelper("ffmpeg.exe"):std::string{};
                if(preferFfmpeg)OpenFfmpeg(ffmpeg,ffmpegExe);
                if(!ffmpeg.Active() && !LoadBass(generation) && !StationChanged(selected))
                    OpenFfmpeg(ffmpeg,ffmpegExe);
                if(ffmpeg.Active())preferFfmpeg=true;
                streamUrl.clear();
            }
            if(StationChanged(selected))return;
            if(!bassStream && !ffmpeg.Active()){
                retryAt=GetTickCount64()+retryMs;
                if(sourceIsTwitch)retryMs=std::min<DWORD>(retryMs*2,8000);
                continue;
            }
            decodedFrames=0;
            resampler={};
            noDataSince=0;
            paceStart=0;
            pacedFrames=0;
            std::lock_guard<std::mutex> guard(requestLock);
            if(StationChanged(selected))return;
            pcmBus.reset();
        }
        const DWORD frameBytes=bassChans*sizeof(float);
        const bool fromFfmpeg=ffmpeg.Active();
        const DWORD bytesRead=fromFfmpeg?ffmpeg.Read(src.data(),blockFrames*frameBytes,frameBytes)
                                  :bassData(bassStream,src.data(),blockFrames*frameBytes);
        const DWORD got=bytesRead<=blockFrames*frameBytes && bytesRead%frameBytes==0
                        ?bytesRead:DWORD(-1);
        if(StationChanged(selected))return;
        if(got==0 || got==0xFFFFFFFF){
            if(!noDataSince)noDataSince=GetTickCount64();
            const ULONGLONG elapsed=GetTickCount64()-noDataSince;
            const DWORD grace=got==0?(fromFfmpeg && !decodedFrames?16000:10000)
                                    :fromFfmpeg?0:2000;
            if(elapsed<grace){Sleep(60);continue;}

            {
                std::lock_guard<std::mutex> guard(requestLock);
                if(StationChanged(selected))return;
                InterlockedExchange(&streamReady,0);
            }
            if(bassStream){bassStreamFree(bassStream);bassStream=0;}
            ffmpeg.Close();
            if(sourceIsTwitch){
                // If this decoder never got going, try the other backend after resolving a fresh URL.
                if(decodedFrames<10ULL*bassFreq)preferFfmpeg=!fromFfmpeg;
                retryAt=GetTickCount64()+retryMs;
                retryMs=std::min<DWORD>(retryMs*2,8000);
            }
            continue;
        }
        noDataSince=0;
        const int frames=static_cast<int>(got/(sizeof(float)*bassChans));
        if(!frames)continue;
        decodedFrames+=static_cast<uint64_t>(frames);
        if(decodedFrames>=10ULL*bassFreq)retryMs=1000;
        const float gain=normalizeSource?leveler.Gain(src.data(),static_cast<size_t>(frames)*bassChans,
                                                     static_cast<float>(frames)/bassFreq,sourceGain):sourceGain;
        const size_t written=resampler.convert(src.data(),frames,static_cast<int>(bassFreq),
                                               static_cast<int>(bassChans),gain,dst.data(),normalizeSource);
        if(!written)continue;
        size_t buffered=0;
        {
            // Validate and commit together so even A -> B -> A cannot publish
            // stale samples or change the new station's readiness.
            std::lock_guard<std::mutex> guard(requestLock);
            if(StationChanged(selected))return;
            buffered=pcmBus.put(reinterpret_cast<const BYTE*>(dst.data()),written*pcmFrameBytes);
            if(buffered>=Broadcast::startupBytes){
                lastProgress=GetTickCount64();
                retriedStall=false;
                InterlockedExchange(&streamReady,1);
            }
        }

        const ULONGLONG now=GetTickCount64();
        if(!paceStart){
            if(buffered<Broadcast::prerollBytes){Sleep(5);continue;}
            paceStart=now;
            continue;
        }
        pacedFrames += written;
        const ULONGLONG target=paceStart+(pacedFrames*1000ULL)/pcmRate;
        if(target>now){
            Sleep(static_cast<DWORD>(std::min<ULONGLONG>(target-now,250)));
        }else if(now-target>1000){
            paceStart=now;
            pacedFrames=0;
        }
    }
}
static DWORD WINAPI DecodeWorker(void*){
    for(;;){
        const DWORD wake=WaitForSingleObject(stationEvent,1000);
        if(wake!=WAIT_OBJECT_0 && wake!=WAIT_TIMEOUT)return 1;
        LONG selected;
        {
            std::lock_guard<std::mutex> guard(requestLock);
            // A synchronous decoder may never return to its own timeout loop.
            // Allow one takeover until playback resumes or the user retunes.
            if(InterlockedCompareExchange(&requestedStation,0,0)<0){
                const LONG active=InterlockedCompareExchange(&activeStation,0,0);
                if(retriedStall || active<0 || !lastProgress ||
                   GetTickCount64()-lastProgress<35000)continue;
                retriedStall=true;
                ++requestGeneration;
                InterlockedExchange(&requestedStation,active);
            }
            selected=InterlockedExchange(&requestedStation,-1);
            if(selected<0 || static_cast<size_t>(selected)>=stations.size())continue;
            decoderGeneration=requestGeneration.load();
            lastProgress=GetTickCount64();
            InterlockedExchange(&streamReady,0);
            pcmBus.reset();
            InterlockedExchange(&activeStation,selected);
        }
        DecodeStation(selected);
        if(bassStream){bassStreamFree(bassStream);bassStream=0;}
        streamUrl.clear();
    }
}

static void StartStream(){
    // Keep a bounded number of workers. Only the latest selection produces PCM.
    // Opening, reading and freeing a stream never hold requestLock.
    std::lock_guard<std::mutex> guard(requestLock);
    if(InterlockedCompareExchange(&requestedStation,0,0)<0)return;
    if(!stationEvent)stationEvent=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    if(!stationEvent)return;
    static unsigned workers=0;
    while(workers<4){
        HANDLE thread=CreateThread(nullptr,0,DecodeWorker,nullptr,0,nullptr);
        if(!thread)break;
        CloseHandle(thread);
        ++workers;
    }
    SetEvent(stationEvent);
}

static MakeReader makeOriginal = nullptr;
static ReaderOpen openOriginal = nullptr;
static ReaderNext nextOriginal = nullptr;
static HRESULT STDMETHODCALLTYPE OpenProbe(void* reader, LPCWSTR path) {

    HRESULT hr = openOriginal(reader, path);

    if (SUCCEEDED(hr)) {
        const bool userMusic=path && FindStringOrdinal(FIND_FROMSTART,path,-1,L"User Music",-1,TRUE)>=0;
        pcmBus.registerReader(reader,userMusic);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE NextProbe(void* reader, WORD stream, void** sample,
    ULONGLONG* sampleTime, ULONGLONG* duration, DWORD* flags, DWORD* output, WORD* actualStream) {
    HRESULT hr = nextOriginal(reader, stream, sample, sampleTime, duration, flags, output, actualStream);
    if (SUCCEEDED(hr) && sample && *sample) {
        // INSSBuffer vtable: IUnknown 0-2; GetLength 3, SetLength 4,
        // GetMaxLength 5, GetBuffer 6, GetBufferAndLength 7.
        auto table = *reinterpret_cast<void***>(*sample);
        auto getData = reinterpret_cast<GetBufferAndLength>(table[7]);
        BYTE* data=nullptr; DWORD length=0;
        HRESULT bufferHr = getData(*sample,&data,&length);
        Broadcast::ReadResult result;
        if ((!output || *output == 0) && SUCCEEDED(bufferHr) && data &&
            length > 0 && length <= pcmBytesPerSecond && length % pcmFrameBytes == 0 &&
            InterlockedCompareExchange(&activeStation,0,0)>=0 && pcmBus.read(reader,data,length,result)) {
            HandlePauseEdge(result.pauseEdge);
            if((result.resumed || result.afterPause) && result.bytes && gameBase)
                RememberNativeDecoder(FindNativeDecoder(_AddressOfReturnAddress()));
        }
    }
    return hr;
}
static bool Patch(void** slot, void* replacement, void** original) {
    std::lock_guard<std::mutex> guard(patchLock);
    if(patchFault || !slot || reinterpret_cast<uintptr_t>(slot)%alignof(void*) ||
       !replacement || !original || *original)return false;
    void* expected=nullptr;
    if(!ReadGameState(reinterpret_cast<uintptr_t>(slot),expected) || !expected || expected==replacement)return false;
    DWORD old=0;
    if (!VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&old)) return false;
    *original=expected;
    const bool installed=InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(slot),
                                                          replacement,expected)==expected;
    if(!installed)*original=nullptr;
    RestoreProtection(slot,sizeof(void*),old);
    return installed;
}
static HRESULT WINAPI MakeProbe(void* cert, DWORD rights, void** reader) {
    HRESULT hr = makeOriginal(cert,rights,reader);

    if (SUCCEEDED(hr) && reader && *reader) {
        static std::mutex readerHookLock;
        std::lock_guard<std::mutex> guard(readerHookLock);
        auto table = *reinterpret_cast<void***>(*reader);
        if (!openOriginal) Patch(&table[3],reinterpret_cast<void*>(&OpenProbe),reinterpret_cast<void**>(&openOriginal));
        if (!nextOriginal) Patch(&table[7],reinterpret_cast<void*>(&NextProbe),reinterpret_cast<void**>(&nextOriginal));
    }
    return hr;
}
static bool HookGameImport(HMODULE module,const char* library,const char* function,
                           void* replacement,void** original) {
    auto base = reinterpret_cast<BYTE*>(module);
    IMAGE_DOS_HEADER header{};
    if(!ReadGameState(reinterpret_cast<uintptr_t>(base),header))return false;
    auto dos=&header;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x1000) return false;
    IMAGE_NT_HEADERS32 image{};
    if(!ReadGameState(reinterpret_cast<uintptr_t>(base+dos->e_lfanew),image))return false;
    auto nt=&image;
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) return false;
    DWORD size=nt->OptionalHeader.SizeOfImage;
    if(size>UINTPTR_MAX-reinterpret_cast<uintptr_t>(base) ||
       nt->OptionalHeader.NumberOfRvaAndSizes<=IMAGE_DIRECTORY_ENTRY_IMPORT)return false;
    auto valid=[size](DWORD rva,DWORD n){return rva && rva<size && n<=size-rva;};
    auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if(!dir.Size || !valid(dir.VirtualAddress,dir.Size))return false;
    auto matches=[&](DWORD rva,const char* expected,bool ignoreCase){
        char text[128]{};
        const size_t length=strlen(expected)+1;
        if(length>sizeof(text) || !valid(rva,length) ||
           !ReadGameBytes(reinterpret_cast<uintptr_t>(base+rva),text,length) || text[length-1])return false;
        return ignoreCase?!_stricmp(text,expected):!strcmp(text,expected);
    };
    for(DWORD i=0;i<dir.Size/sizeof(IMAGE_IMPORT_DESCRIPTOR);++i){
        DWORD at=dir.VirtualAddress+i*sizeof(IMAGE_IMPORT_DESCRIPTOR);
        if(!valid(at,sizeof(IMAGE_IMPORT_DESCRIPTOR)))break;
        IMAGE_IMPORT_DESCRIPTOR descriptor{};
        if(!ReadGameState(reinterpret_cast<uintptr_t>(base+at),descriptor))return false;
        auto d=&descriptor;
        if(!d->Name)break;
        if(!valid(d->FirstThunk,4)||!valid(d->OriginalFirstThunk,4)||!matches(d->Name,library,true))continue;
        const DWORD remaining=size-std::max<DWORD>(d->FirstThunk,d->OriginalFirstThunk);
        for(DWORD j=0;j<remaining/sizeof(IMAGE_THUNK_DATA32);++j){
            DWORD a=d->OriginalFirstThunk+j*sizeof(IMAGE_THUNK_DATA32),b=d->FirstThunk+j*sizeof(IMAGE_THUNK_DATA32);
            if(!valid(a,sizeof(IMAGE_THUNK_DATA32))||!valid(b,sizeof(IMAGE_THUNK_DATA32)))break;
            DWORD name=0;
            if(!ReadGameState(reinterpret_cast<uintptr_t>(base+a),name)||!name)break;
            if(IMAGE_SNAP_BY_ORDINAL32(name)||!valid(name,3))continue;
            if(matches(name+offsetof(IMAGE_IMPORT_BY_NAME,Name),function,false))
                return Patch(reinterpret_cast<void**>(base+b),replacement,original);
        }
    }
    return false;
}
#include "RadioMenu.h"

static DWORD WINAPI Worker(void* context){
    // The window, mixer and COM callbacks must remain valid until process exit.
    HMODULE pinned=nullptr;
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
                           static_cast<LPCWSTR>(context),&pinned) || pinned!=context)return 0;
    char path[MAX_PATH]{};
    const DWORD length=GetModuleFileNameA(static_cast<HMODULE>(context),path,MAX_PATH);
    if(!length || length>=MAX_PATH)return 0;
    moduleDir=std::string(path).substr(0,std::string(path).find_last_of("\\/"));
    HMODULE game=GetModuleHandleW(nullptr);
    IsPauseMenuActive pauseQuery=FindPauseQuery(game);
    if(pauseQuery)gameBase=reinterpret_cast<uintptr_t>(game);

    pcmBus.setPauseQuery(pauseQuery);

    iniFile=moduleDir+"\\RadioStream.ini";
    LoadStations();
    char active[128]{};
    GetPrivateProfileStringA("RadioStream","ActiveSource","",active,sizeof(active),iniFile.c_str());
    for(size_t i=0;i<stations.size();++i)
        if(!_stricmp(stations[i].key.c_str(),active)){InterlockedExchange(&activeStation,static_cast<LONG>(i));break;}
    LONG index=InterlockedCompareExchange(&activeStation,0,0);
    if(index>=0 && static_cast<size_t>(index)<stations.size()){
        RequestStation(index);
        StartStream();
    }

    HookGameImport(game,"WMVCore.dll","WMCreateSyncReader",
                   reinterpret_cast<void*>(&MakeProbe),reinterpret_cast<void**>(&makeOriginal));
    radio_menu::Install(game);
    HANDLE pause=CreateThread(nullptr,0,PauseWorker,nullptr,0,nullptr);
    if(pause)CloseHandle(pause);
    return 0;
}
BOOL APIENTRY DllMain(HMODULE self,DWORD reason,LPVOID){
    if(reason==DLL_PROCESS_ATTACH){
        DisableThreadLibraryCalls(self);
        HANDLE worker=CreateThread(nullptr,0,Worker,self,0,nullptr);
        if(worker)CloseHandle(worker);
    }
    return TRUE;
}

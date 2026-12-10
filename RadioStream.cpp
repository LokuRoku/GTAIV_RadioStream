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
static bool sourceIsHls=false;
static std::string moduleDir, sourceType, sourceInput;
static DWORD bassFreq=0,bassChans=0;
static HMODULE bassLib=nullptr;
static bool bassInitialized=false;
static HSTREAM bassStream=0;
static volatile LONG streamStarted=0, streamReady=0;
static std::string streamUrl;
static float sourceGain=1.0f;
struct Station { std::string key, name, type, url; float gain; };
static std::vector<Station> stations; // initialized before menu thread starts; immutable afterwards
static std::string iniFile;
static volatile LONG requestedStation=-1, activeStation=-1;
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
    };

    struct MixAnchor {
        uint64_t pos=0;
        uint64_t generation=0;
        bool ready=false;
    };

    size_t readMixChannel(MixCursor& cursor,MixAnchor& anchor,DWORD channel,BYTE* out,size_t bytes){
        std::unique_lock<std::mutex> guard(lock,std::try_to_lock);
        if(!guard || channel>1 || bytes%sizeof(int16_t))return 0;
        constexpr size_t lead=pcmBytesPerSecond/2;
        constexpr size_t fadeLength=pcmRate/10;
        const uint64_t oldest=end>buf.size()?end-buf.size():0;
        if(!anchor.ready || anchor.generation!=generation || anchor.pos<oldest){
            if(end<lead)return 0;
            anchor={end-lead,generation,true};
        }
        if(!cursor.started || cursor.generation!=generation || cursor.pos<oldest)
            cursor={anchor.pos,generation,fadeLength,true};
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
    if(!CanPatchMixerCopies())return false;
    auto* first=reinterpret_cast<BYTE*>(gameBase+firstCopyRva);
    auto* second=reinterpret_cast<BYTE*>(gameBase+secondCopyRva);
    auto* bridge=reinterpret_cast<BYTE*>(gameBase+mixerBridgeRva);
    constexpr size_t patchSpan=mixerBridgeRva-firstCopyRva+5;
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
    if(FlushInstructionCache(GetCurrentProcess(),bridge,5) &&
       InterlockedCompareExchange(firstWord,newWord,oldWord)==oldWord){
        // The first CALL's high displacement byte is preserved. Its remaining
        // bytes and the second CALL's full displacement are aligned stores.
        installed=InterlockedCompareExchange(secondOperand,static_cast<LONG>(secondNew),
                                              static_cast<LONG>(secondOriginal))==static_cast<LONG>(secondOriginal);
        if(!installed)InterlockedCompareExchange(firstWord,oldWord,newWord);
    }
    FlushInstructionCache(GetCurrentProcess(),first,patchSpan);
    DWORD ignored=0;
    VirtualProtect(first,patchSpan,old,&ignored);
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
static bool ResolveSource(){
    std::string type=sourceType;
    if(type=="Direct" || type=="direct" || type.empty() ||
       type=="HLS" || type=="hls" || type=="DirectHLS"){
        streamUrl=sourceInput;
        sourceIsHls=(type=="HLS" || type=="hls" || type=="DirectHLS" || IsHlsUrl(streamUrl));
        return !streamUrl.empty();
    }
    if(type!="TwitchLive" && type!="twitch" && type!="Twitch"){
         return false;
    }
    // yt-dlp returns a short-lived HLS URL. Never persist or log that URL.
    std::string exe=moduleDir+"\\yt-dlp.exe";
    // Accept a single Twitch channel name as the URL path.
    const std::string prefix="https://www.twitch.tv/";
    if(sourceInput.compare(0,prefix.size(),prefix) || sourceInput.size()<=prefix.size() ||
       sourceInput.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_",prefix.size())!=std::string::npos){

        return false;
    }
    DWORD attrs=GetFileAttributesA(exe.c_str());
    if(attrs==INVALID_FILE_ATTRIBUTES || (attrs&FILE_ATTRIBUTE_DIRECTORY)){

        return false;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
    HANDLE rd=nullptr, wr=nullptr;
    if(!CreatePipe(&rd,&wr,&sa,0)){return false;}
    SetHandleInformation(rd,HANDLE_FLAG_INHERIT,0);
    STARTUPINFOA si{}; si.cb=sizeof(si);
    si.dwFlags=STARTF_USESTDHANDLES|STARTF_USESHOWWINDOW;
    si.wShowWindow=SW_HIDE;
    si.hStdInput=GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput=wr;
    si.hStdError=wr;
    PROCESS_INFORMATION pi{};
    std::string args="\""+exe+"\" --no-config --no-warnings --no-playlist --skip-download -f \"bestaudio/best\" -g \""+sourceInput+"\"";
    std::vector<char> cmd(args.begin(),args.end());cmd.push_back(0);
    BOOL launched=CreateProcessA(exe.c_str(),cmd.data(),nullptr,nullptr,TRUE,
                                 CREATE_NO_WINDOW,nullptr,moduleDir.c_str(),&si,&pi);
    CloseHandle(wr);
    if(!launched){CloseHandle(rd);return false;}
    // stderr shares the pipe; never log raw output (it may contain signed URLs).
    std::string result;
    ULONGLONG deadline=GetTickCount64()+30000;
    bool timedOut=false;
    for(;;){
        DWORD avail=0;
        if(!PeekNamedPipe(rd,nullptr,0,nullptr,&avail,nullptr))break;
        if(avail){
            char block[4096];DWORD n=0;
            if(!ReadFile(rd,block,std::min<DWORD>(avail,sizeof(block)),&n,nullptr))break;
            if(result.size()<65536)result.append(block,std::min<size_t>(n,65536-result.size()));
        } else {
            if(WaitForSingleObject(pi.hProcess,0)==WAIT_OBJECT_0)break;
            if(GetTickCount64()>deadline){timedOut=true;TerminateProcess(pi.hProcess,1);break;}
            Sleep(20);
        }
    }
    // Drain trailing data (eg. a final newline emitted immediately before exit).
    DWORD avail=0;
    while(PeekNamedPipe(rd,nullptr,0,nullptr,&avail,nullptr) && avail){
        char block[4096];DWORD n=0;
        if(!ReadFile(rd,block,std::min<DWORD>(avail,sizeof(block)),&n,nullptr))break;
        if(result.size()<65536)result.append(block,std::min<size_t>(n,65536-result.size()));
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess,1000);
    DWORD rc=1;GetExitCodeProcess(pi.hProcess,&rc);
    CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
    streamUrl.clear();
    size_t begin=0;
    while(begin<result.size()){
        size_t end=result.find_first_of("\r\n",begin);
        std::string line=result.substr(begin,end==std::string::npos?std::string::npos:end-begin);
        if(line.rfind("https://",0)==0 || line.rfind("http://",0)==0){streamUrl=line;break;}
        if(end==std::string::npos)break;
        begin=end+1;
    }
    if(timedOut){streamUrl.clear();return false;}
    if(rc!=0 || streamUrl.empty()){
        streamUrl.clear();return false;
    }
    sourceIsHls=true;

    return true;
}
static bool LoadBass(){
    if(!bassLib)bassLib=LoadLibraryA((moduleDir+"\\bass.dll").c_str());
    if(!bassLib){return false;}
    bassInit=reinterpret_cast<BASS_Init_t>(GetProcAddress(bassLib,"BASS_Init"));
    bassURL=reinterpret_cast<BASS_StreamCreateURL_t>(GetProcAddress(bassLib,"BASS_StreamCreateURL"));
    bassData=reinterpret_cast<BASS_ChannelGetData_t>(GetProcAddress(bassLib,"BASS_ChannelGetData"));
    bassInfo=reinterpret_cast<BASS_ChannelGetInfo_t>(GetProcAddress(bassLib,"BASS_ChannelGetInfo"));
    bassStreamFree=reinterpret_cast<BASS_StreamFree_t>(GetProcAddress(bassLib,"BASS_StreamFree"));
    bassPluginLoad=reinterpret_cast<BASS_PluginLoad_t>(GetProcAddress(bassLib,"BASS_PluginLoad"));
    if(!bassInit||!bassURL||!bassData||!bassInfo||!bassStreamFree){return false;}
    if(!bassInitialized){
        if(!bassInit(0,48000,0,nullptr,nullptr)){return false;}
        bassInitialized=true;
        if(bassPluginLoad){
            hlsPath=moduleDir+"\\basshls.dll";
            std::string aac=moduleDir+"\\bass_aac.dll";
            bassPluginLoad(hlsPath.c_str(),0);
            hlsLib=LoadLibraryA(hlsPath.c_str());
            bassPluginLoad(aac.c_str(),0);

        }
    }
    if(sourceIsHls){
        if(!bassPluginLoad){return false;}
        if(!hlsLib){return false;}
        bassHlsURL=reinterpret_cast<BASS_HLS_StreamCreateURL_t>(hlsLib?GetProcAddress(hlsLib,"BASS_HLS_StreamCreateURL"):nullptr);
        if(!bassHlsURL){return false;}

        bassStream=bassHlsURL(streamUrl.c_str(),BASS_STREAM_DECODE|BASS_SAMPLE_FLOAT,nullptr,nullptr);
    } else {

        bassStream=bassURL(streamUrl.c_str(),0,BASS_STREAM_BLOCK|BASS_STREAM_DECODE|BASS_SAMPLE_FLOAT,nullptr,nullptr);
    }
    if(!bassStream){return false;}
    BassInfo ci{};
    if(!bassInfo(bassStream,&ci) || (ci.chans!=1 && ci.chans!=2) || ci.freq<minInputRate || ci.freq>96000){bassStreamFree(bassStream);bassStream=0;return false;}
    bassFreq=ci.freq; bassChans=ci.chans;

    return true;
}
// Enumeration uses the Windows INI API, including section names.
static void LoadStations(){
    std::vector<char> sections(65536,0);
    GetPrivateProfileSectionNamesA(sections.data(),static_cast<DWORD>(sections.size()),iniFile.c_str());
    for(const char* p=sections.data();*p;p+=strlen(p)+1){
        if(_strnicmp(p,"Source.",7) || !p[7])continue;
        char name[256]{},type[64]{},url[2048]{},gain[64]{};
        GetPrivateProfileStringA(p,"Name",p+7,name,sizeof(name),iniFile.c_str());
        GetPrivateProfileStringA(p,"Type","Direct",type,sizeof(type),iniFile.c_str());
        GetPrivateProfileStringA(p,"URL","",url,sizeof(url),iniFile.c_str());
        GetPrivateProfileStringA(p,"Volume","1.0",gain,sizeof(gain),iniFile.c_str());
        if(GetPrivateProfileIntA(p,"Enabled",1,iniFile.c_str())==0 || !*url)continue;
        char* tail=nullptr;errno=0;float vol=strtof(gain,&tail);
        if(errno==ERANGE || tail==gain || *tail || !std::isfinite(vol) || vol<0 || vol>4)vol=1.f;
        stations.push_back({p+7,name,type,url,vol});
    }
}
static void SetSource(int i){
    const Station& s=stations.at(static_cast<size_t>(i));
    sourceType=s.type;sourceInput=s.url;sourceGain=s.gain;

}
// INI station names are UTF-8 bytes. Win32 Unicode controls require UTF-16.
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
// UI only posts a request. The decode worker alone frees and reopens BASS.
static HWND stationList=nullptr,statusLabel=nullptr;
static volatile LONG menuVisible=0;
static void RefreshStatus(){
    if(!statusLabel)return;
    LONG pending=InterlockedCompareExchange(&requestedStation,0,0);
    LONG a=InterlockedCompareExchange(&activeStation,0,0);
    std::wstring text=L"Current: ";
    text+=(a>=0 && static_cast<size_t>(a)<stations.size())?Utf8ToWide(stations[a].name):L"none";
    if(pending>=0)text+=L" (switch requested)";
    else if(a>=0)text+=InterlockedCompareExchange(&streamReady,0,0)?L" (connected)":L" (buffering...)";
    SetWindowTextW(statusLabel,text.c_str());
}
static void ChooseStation(){
    LRESULT i=SendMessageA(stationList,LB_GETCURSEL,0,0);
    if(i==LB_ERR || static_cast<size_t>(i)>=stations.size())return;
    InterlockedExchange(&requestedStation,static_cast<LONG>(i));
    StartStream();

    SetWindowTextA(statusLabel,"Switching source...");
}
static LRESULT CALLBACK MenuProc(HWND h,UINT msg,WPARAM w,LPARAM l){
    switch(msg){
    case WM_COMMAND:
        if(LOWORD(w)==101 && HIWORD(w)==LBN_DBLCLK){ChooseStation();return 0;}
        if(LOWORD(w)==102){ChooseStation();return 0;}
        if(LOWORD(w)==103){ShowWindow(h,SW_HIDE);InterlockedExchange(&menuVisible,0);return 0;}
        break;
    case WM_CLOSE: ShowWindow(h,SW_HIDE);InterlockedExchange(&menuVisible,0);return 0;
    case WM_TIMER: RefreshStatus();return 0;
    }
    return DefWindowProcA(h,msg,w,l);
}

static DWORD WINAPI MenuWorker(void* arg){
    HINSTANCE inst=static_cast<HINSTANCE>(arg);
    WNDCLASSA cls{};cls.lpfnWndProc=MenuProc;cls.hInstance=inst;
    cls.lpszClassName="RadioStreamStationMenu";cls.hbrBackground=GetSysColorBrush(COLOR_WINDOW);
    cls.hCursor=LoadCursor(nullptr,IDC_ARROW);
    if(!RegisterClassA(&cls)){return 0;}
    HWND h=CreateWindowExA(WS_EX_TOPMOST|WS_EX_TOOLWINDOW,cls.lpszClassName,"Radio Stream - stations",
        WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX,100,100,450,365,nullptr,nullptr,inst,nullptr);
    if(!h){return 0;}
    CreateWindowExA(0,"STATIC","Select a station and click Connect",WS_CHILD|WS_VISIBLE,
        15,12,400,20,h,nullptr,inst,nullptr);
    stationList=CreateWindowExW(WS_EX_CLIENTEDGE,L"LISTBOX",nullptr,
        WS_CHILD|WS_VISIBLE|WS_VSCROLL|LBS_NOTIFY,15,38,405,230,h,reinterpret_cast<HMENU>(101),inst,nullptr);
    for(size_t i=0;i<stations.size();++i){
        std::wstring label=Utf8ToWide(stations[i].name)+L"  ["+Utf8ToWide(stations[i].type)+L"]";
        SendMessageW(stationList,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(label.c_str()));
    }
    LONG active=InterlockedCompareExchange(&activeStation,0,0);
    if(active>=0 && static_cast<size_t>(active)<stations.size())SendMessageA(stationList,LB_SETCURSEL,active,0);
    CreateWindowExA(0,"BUTTON","Connect",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,
        15,279,110,27,h,reinterpret_cast<HMENU>(102),inst,nullptr);
    CreateWindowExA(0,"BUTTON","Close",WS_CHILD|WS_VISIBLE|BS_PUSHBUTTON,
        132,279,90,27,h,reinterpret_cast<HMENU>(103),inst,nullptr);
    statusLabel=CreateWindowExW(0,L"STATIC",L"",WS_CHILD|WS_VISIBLE,
        15,315,405,20,h,nullptr,inst,nullptr);
    SetTimer(h,1,300,nullptr);
    RefreshStatus();
    bool wasDown=false;
    MSG message{};
    for(;;){
        while(PeekMessageA(&message,nullptr,0,0,PM_REMOVE)){
            if(message.message==WM_QUIT)return 0;
            if(!IsDialogMessageA(h,&message)){TranslateMessage(&message);DispatchMessageA(&message);}
        }
        HandlePauseEdge(pcmBus.pollPause());
        UpdateLateMixVoices();
        bool down=(GetAsyncKeyState(VK_F10)&0x8000)!=0;
        if(down && !wasDown){
            bool show=InterlockedCompareExchange(&menuVisible,0,0)==0;
            InterlockedExchange(&menuVisible,show?1:0);
            ShowWindow(h,show?SW_SHOWNORMAL:SW_HIDE);
            if(show){SetForegroundWindow(h);SetFocus(stationList);}
        }
        wasDown=down;
        Sleep(25);
    }
}
class Resampler {
    // Source position relative to the current block, in units of 1/pcmRate.
    static constexpr int denominator=static_cast<int>(pcmRate);
    int phase=0;
    float previous[2]{};

public:
    size_t convert(const float* src,int frames,int rate,int channels,float gain,int16_t* dst){
        const int end=(frames-1)*denominator;
        size_t written=0;
        for(;phase<end;phase+=rate){
            const int index=phase<0?-1:phase/denominator;
            const float fraction=static_cast<float>(phase-index*denominator)/denominator;
            for(int channel=0;channel<2;++channel){
                const int inputChannel=channels==1?0:channel;
                const float left=index<0?previous[channel]:src[index*channels+inputChannel];
                const float right=src[(index+1)*channels+inputChannel];
                const float scaled=(left+(right-left)*fraction)*gain*32767.0f;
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

static DWORD WINAPI DecodeWorker(void*){
    // Requests posted during a BASS call remain pending until the call returns.
    constexpr int blockFrames=4096;
    constexpr int maxUpsample=pcmRate/minInputRate;
    std::vector<float> src(blockFrames*2);
    std::vector<int16_t> dst(blockFrames*maxUpsample*2);
    Resampler resampler;
    LONG selected=-1;
    DWORD noDataSince=0;
    ULONGLONG paceStart=0;
    uint64_t pacedFrames=0;
    for(;;){
        const LONG request=InterlockedExchange(&requestedStation,-1);
        if(request>=0 && request!=selected){
            InterlockedExchange(&streamReady,0);
            if(bassStream){bassStreamFree(bassStream);bassStream=0;}
            selected=request;
            SetSource(selected);
            pcmBus.reset();
            InterlockedExchange(&activeStation,selected);
            WritePrivateProfileStringA("RadioStream","ActiveSource",stations[selected].key.c_str(),iniFile.c_str());

        }
        if (!bassStream) {
            if(selected<0 || !ResolveSource() || !LoadBass()){
                if(InterlockedCompareExchange(&requestedStation,0,0)<0)Sleep(1000);
                continue;
            }
            const LONG pending=InterlockedCompareExchange(&requestedStation,0,0);
            if(pending>=0 && pending!=selected){
                bassStreamFree(bassStream);
                bassStream=0;
                continue;
            }
            resampler={};
            noDataSince=0;
            paceStart=0;
            pacedFrames=0;
            pcmBus.reset();
        }
        const DWORD got=bassData(bassStream,src.data(),blockFrames*bassChans*sizeof(float));
        const LONG pending=InterlockedCompareExchange(&requestedStation,0,0);
        if(pending>=0 && pending!=selected)continue;
        if(got==0 || got==0xFFFFFFFF){
            if(!noDataSince)noDataSince=GetTickCount();
            const DWORD elapsed=GetTickCount()-noDataSince;
            const DWORD grace=(got==0)?10000:2000;
            if(elapsed<grace){Sleep(60);continue;}

            InterlockedExchange(&streamReady,0);
            bassStreamFree(bassStream);
            bassStream=0;
            continue;
        }
        noDataSince=0;
        const int frames=static_cast<int>(got/(sizeof(float)*bassChans));
        if(!frames)continue;
        const size_t written=resampler.convert(src.data(),frames,static_cast<int>(bassFreq),
                                               static_cast<int>(bassChans),sourceGain,dst.data());
        if(!written)continue;
        const size_t buffered=pcmBus.put(reinterpret_cast<const BYTE*>(dst.data()),written*pcmFrameBytes);
        if(buffered>=Broadcast::startupBytes)InterlockedExchange(&streamReady,1);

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
static void StartStream(){
    if(InterlockedCompareExchange(&streamStarted,1,0)!=0)return;
    HANDLE thread=CreateThread(nullptr,0,DecodeWorker,nullptr,0,nullptr);
    if(thread)CloseHandle(thread);else {InterlockedExchange(&streamStarted,0);}
}

static MakeReader makeOriginal = nullptr;
static ReaderOpen openOriginal = nullptr;
static ReaderNext nextOriginal = nullptr;
static HRESULT STDMETHODCALLTYPE OpenProbe(void* reader, LPCWSTR path) {

    HRESULT hr = openOriginal(reader, path);

    if (SUCCEEDED(hr)) {
        pcmBus.registerReader(reader,path && wcsstr(path,L"User Music"));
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
    if (!slot || !*slot) return false;
    DWORD old=0;
    if (!VirtualProtect(slot,sizeof(void*),PAGE_READWRITE,&old)) return false;
    *original = *slot;
    InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(slot), replacement);
    DWORD ignored=0; VirtualProtect(slot,sizeof(void*),old,&ignored);
    return true;
}
static HRESULT WINAPI MakeProbe(void* cert, DWORD rights, void** reader) {
    HRESULT hr = makeOriginal(cert,rights,reader);

    if (SUCCEEDED(hr) && reader && *reader) {
        auto table = *reinterpret_cast<void***>(*reader);
        if (!openOriginal) Patch(&table[3],reinterpret_cast<void*>(&OpenProbe),reinterpret_cast<void**>(&openOriginal));
        if (!nextOriginal) Patch(&table[7],reinterpret_cast<void*>(&NextProbe),reinterpret_cast<void**>(&nextOriginal));
    }
    return hr;
}
static bool HookGameImport(HMODULE module) {
    auto base = reinterpret_cast<BYTE*>(module);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x1000) return false;
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) return false;
    DWORD size=nt->OptionalHeader.SizeOfImage;
    auto valid=[size](DWORD rva,DWORD n){return rva && rva<size && n<=size-rva;};
    auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!valid(dir.VirtualAddress,sizeof(IMAGE_IMPORT_DESCRIPTOR))) return false;
    for(DWORD i=0;i<dir.Size/sizeof(IMAGE_IMPORT_DESCRIPTOR);++i){
        DWORD at=dir.VirtualAddress+i*sizeof(IMAGE_IMPORT_DESCRIPTOR);
        if(!valid(at,sizeof(IMAGE_IMPORT_DESCRIPTOR)))break;
        auto d=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+at);
        if(!d->Name)break;
        if(!valid(d->Name,12)||!d->FirstThunk||!d->OriginalFirstThunk)continue;
        if(_stricmp(reinterpret_cast<char*>(base+d->Name),"WMVCore.dll"))continue;
        for(DWORD j=0;j<size/sizeof(IMAGE_THUNK_DATA32);++j){
            DWORD a=d->OriginalFirstThunk+j*sizeof(IMAGE_THUNK_DATA32),b=d->FirstThunk+j*sizeof(IMAGE_THUNK_DATA32);
            if(!valid(a,sizeof(IMAGE_THUNK_DATA32))||!valid(b,sizeof(IMAGE_THUNK_DATA32)))break;
            auto name=reinterpret_cast<IMAGE_THUNK_DATA32*>(base+a);
            auto call=reinterpret_cast<IMAGE_THUNK_DATA32*>(base+b);
            if(!name->u1.AddressOfData||!call->u1.Function)break;
            if(IMAGE_SNAP_BY_ORDINAL32(name->u1.Ordinal)||!valid(name->u1.AddressOfData,4))continue;
            auto entry=reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base+name->u1.AddressOfData);
            if(!strcmp(reinterpret_cast<char*>(entry->Name),"WMCreateSyncReader"))
                return Patch(reinterpret_cast<void**>(&call->u1.Function),reinterpret_cast<void*>(&MakeProbe),reinterpret_cast<void**>(&makeOriginal));
        }
    }
    return false;
}
static DWORD WINAPI Worker(void* context){
    char path[MAX_PATH]{};
    if(!GetModuleFileNameA(static_cast<HMODULE>(context),path,MAX_PATH))return 0;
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
        InterlockedExchange(&requestedStation,index);
        StartStream();
    }

    HANDLE menu=CreateThread(nullptr,0,MenuWorker,context,0,nullptr);
    if(menu)CloseHandle(menu);
    HookGameImport(game);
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

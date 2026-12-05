// RadioStream: BASS decode-only live stream injected into GTA IV Independence FM.
// BASS decodes; GTA IV performs all playback and spatial/native radio processing.
// Network stream is started on ASI load, before User Music is opened.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <unknwn.h>
#include <intrin.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <string>
#include <vector>
#include <cstdint>
#include <cstdlib>
#include <cerrno>
#include <cctype>
#pragma comment(lib, "User32.lib")
#ifdef _MSC_VER
#pragma intrinsic(_ReturnAddress)
#else
#define _ReturnAddress() __builtin_return_address(0)
#endif
using MakeReader = HRESULT (WINAPI*)(void*, DWORD, void**);
using ReaderOpen = HRESULT (STDMETHODCALLTYPE*)(void*, LPCWSTR);
using ReaderNext = HRESULT (STDMETHODCALLTYPE*)(void*, WORD, void**, ULONGLONG*, ULONGLONG*, DWORD*, DWORD*, WORD*);
using GetOutputCount = HRESULT (STDMETHODCALLTYPE*)(void*, DWORD*);
using GetOutputProps = HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, void**);
using GetMediaType = HRESULT (STDMETHODCALLTYPE*)(void*, void*, DWORD*);
using Release = ULONG (STDMETHODCALLTYPE*)(void*);
using GetBufferAndLength = HRESULT (STDMETHODCALLTYPE*)(void*, BYTE**, DWORD*);
using GetReadStreamSamples = HRESULT (STDMETHODCALLTYPE*)(void*, WORD, BOOL*);

// BASS is used only to decode; there is no BASS_ChannelPlay.
using HSTREAM = DWORD;
using BASS_Init_t = BOOL (WINAPI*)(int,DWORD,DWORD,HWND,void*);
using BASS_StreamCreateURL_t = HSTREAM (WINAPI*)(const char*,DWORD,DWORD,void*,void*);
using BASS_ChannelGetData_t = DWORD (WINAPI*)(DWORD,void*,DWORD);
using BASS_ChannelGetInfo_t = BOOL (WINAPI*)(DWORD,void*);
using BASS_ErrorGetCode_t = int (WINAPI*)();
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
static BASS_ErrorGetCode_t bassError=nullptr;
static BASS_StreamFree_t bassStreamFree=nullptr;
static BASS_PluginLoad_t bassPluginLoad=nullptr;
static BASS_HLS_StreamCreateURL_t bassHlsURL=nullptr;
static DWORD bassHlsPlugin=0,bassAacPlugin=0;
static HMODULE hlsLib=nullptr;
static std::string hlsPath;
static bool sourceIsHls=false;
static std::string moduleDir, sourceType, sourceName, sourceInput;
static DWORD bassFreq=0,bassChans=0;
static bool bassInitialized=false;
static HSTREAM bassStream=0;
static volatile LONG streamStarted=0, streamReady=0;
static volatile LONG reconnectCount=0;
static volatile LONG resyncCount=0;
static std::string streamUrl;
static float sourceGain=1.0f;
struct Station { std::string key, name, type, url; float gain; };
static std::vector<Station> stations; // initialized before menu thread starts; immutable afterwards
static std::string iniFile;
static volatile LONG requestedStation=-1, activeStation=-1;
static volatile LONG sourceRequestSerial=0;
static void Log(const char* fmt, ...);
static void StartStream();
// Bounded broadcast timeline: all readers see the same live PCM, independently.
// All offsets are byte counts, always 4-byte stereo PCM frames.
class Broadcast {
    std::vector<BYTE> buf;
    CRITICAL_SECTION cs;
    uint64_t end=0;
    uint64_t generation=0;
    struct Cursor { void* reader=nullptr; uint64_t pos=0, epoch=0; } readers[64];
    size_t index=0;
    // User Music readers often prefetch several seconds ahead in a burst.
    // Keep a generous live cushion so a reader does not immediately catch up
    // with the producer and turn a short prefetch burst into silence.
    static constexpr size_t preroll=48000*4*10; // 10 seconds behind live
public:
    Broadcast():buf(48000*4*30) {InitializeCriticalSection(&cs);}
    size_t buffered(){
        EnterCriticalSection(&cs);
        size_t n=static_cast<size_t>(std::min<uint64_t>(end,buf.size()));
        LeaveCriticalSection(&cs);
        return n;
    }
    ~Broadcast(){DeleteCriticalSection(&cs);}
    void reset(){EnterCriticalSection(&cs); ++generation; end=0; for(auto &r:readers){r.pos=0;r.epoch=0;} LeaveCriticalSection(&cs);}
    void registerReader(void* reader){
        EnterCriticalSection(&cs);
        Cursor* cur=nullptr;
        for(auto &r:readers) if(r.reader==reader){cur=&r;break;}
        if(!cur){for(auto &r:readers) if(!r.reader){cur=&r;break;}}
        if(!cur){cur=&readers[index++%64];}
        cur->reader=reader;
        cur->epoch=generation;
        cur->pos=end>preroll?end-preroll:0;
        cur->pos-=cur->pos%4;
        LeaveCriticalSection(&cs);
    }
    void put(const BYTE* p,size_t len){
        len-=len%4; if(!len)return;
        EnterCriticalSection(&cs);
        // Discard oldest data, never block the decoder because a reader is paused.
        if(len>buf.size()){p+=len-buf.size();len=buf.size();}
        size_t at=static_cast<size_t>(end%buf.size());
        size_t first=std::min(len,buf.size()-at);
        memcpy(buf.data()+at,p,first);
        if(len>first)memcpy(buf.data(),p+first,len-first);
        end+=len;
        size_t queuedNow=static_cast<size_t>(std::min<uint64_t>(end,buf.size()));
        LeaveCriticalSection(&cs);
        if(len==0) Log("put written=0 queued=%zu end=%llu gen=%llu",queuedNow,end,generation);
        else if(queuedNow%48000==0) Log("put written=%zu queued=%zu end=%llu gen=%llu",len,queuedNow,end,generation);
    }
    size_t get(void* reader,BYTE* out,size_t len,bool &resynced,uint64_t gameTime=0){
        resynced=false;
        uint64_t posBefore=0;
        // A short wait is safer than returning a zero-length sample: the GTA
        // audio thread can occasionally request data exactly at the live edge.
        // The decoder is paced, so this normally waits only one PCM chunk.
        for(int attempt=0; attempt<20; ++attempt){
            EnterCriticalSection(&cs);
            Cursor* cur=nullptr;
            for(auto &r:readers)if(r.reader==reader){cur=&r;break;}
            if(!cur){LeaveCriticalSection(&cs);return 0;}
            if(cur->epoch!=generation){cur->pos=end>preroll?end-preroll:0;cur->pos-=cur->pos%4;cur->epoch=generation;resynced=true;}
            uint64_t oldest=end>buf.size()?end-buf.size():0;
            if(cur->pos<oldest){
                cur->pos=end>preroll?end-preroll:oldest;
                cur->pos-=cur->pos%4;
                resynced=true;
            }
            if(cur->pos>end){cur->pos=end;cur->pos-=cur->pos%4;}
            // Game-time sync: if the caller provided the game sample time and
            // the reader is behind it by more than preroll, pull the cursor to
            // the game time (never below oldest). This is what stops a pause
            // from "playing out the buffer" — the reader jumps to where the
            // game actually is, not to where the ring happens to be.
            if(gameTime!=0 && cur->pos + preroll < gameTime){
                uint64_t target=gameTime>preroll?gameTime-preroll:0;
                if(target<oldest)target=oldest;
                if(target>end)target=end;
                target-=target%4;
                if(target!=cur->pos){cur->pos=target;resynced=true;}
                Log("GAME_SYNC reader=%p gameTime=%llu pos=%llu->%llu oldest=%llu",reader,gameTime,posBefore,cur->pos,oldest);
            }
            // Never return data that would cross the live edge: a partial read
            // here means the reader is racing the producer and would get stale
            // bytes from the previous wrap of the circular buffer.
            if(cur->pos + len > end){
                // Reader is racing the producer: do not return a partial buffer
                // that would wrap and deliver stale bytes from the previous cycle.
                LeaveCriticalSection(&cs);
                Sleep(5);
                continue;
            }
            // Do not return a partial read either: a short n here means the
            // buffer wrapped mid-request and the tail would be stale. Wait for
            // the producer to fill the full window.
            size_t n=static_cast<size_t>(std::min<uint64_t>(len,end-cur->pos));n-=n%4;
            if(n<len && streamReady && attempt<19){
                // Partial read = buffer wrapped mid-request; the tail would be
                // stale. Wait for the producer to fill the full window.
                LeaveCriticalSection(&cs);
                Sleep(5);
                continue;
            }
            if(n==0 && streamReady && attempt<19){
                LeaveCriticalSection(&cs);
                Sleep(5);
                continue;
            }
            posBefore=cur->pos;
            size_t at=static_cast<size_t>(cur->pos%buf.size());
            size_t first=std::min(n,buf.size()-at);
            if(first)memcpy(out,buf.data()+at,first);
            if(n>first)memcpy(out+first,buf.data(),n-first);
            cur->pos+=n;
            LeaveCriticalSection(&cs);
            if(n==0 || n<len || resynced) Log("get req=%zu n=%zu resync=%d pos=%llu->%llu oldest=%llu gameTime=%llu",len,n,resynced,posBefore,cur->pos,oldest,gameTime);
            if(resynced && gameTime!=0) Log("GAME_SYNC reader=%p gameTime=%llu pos=%llu->%llu oldest=%llu",reader,gameTime,posBefore,cur->pos,oldest);
            return n;
        }
        return 0;
    }
};
static Broadcast pcmBus;
static volatile LONG decodeCalls=0;
static volatile LONG decodedBytes=0;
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
        Log("SOURCE unsupported Type=%s",type.c_str()); return false;
    }
    // yt-dlp returns a short-lived HLS URL. Never persist or log that URL.
    std::string exe=moduleDir+"\\yt-dlp.exe";
    // The URL is passed to cmd.exe by _popen. Reject shell metacharacters.
    const std::string prefix="https://www.twitch.tv/";
    if(sourceInput.compare(0,prefix.size(),prefix) || sourceInput.size()<=prefix.size() ||
       sourceInput.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_",prefix.size())!=std::string::npos){
        Log("TWITCH invalid channel URL; expected https://www.twitch.tv/channel_name");
        return false;
    }
    DWORD attrs=GetFileAttributesA(exe.c_str());
    if(attrs==INVALID_FILE_ATTRIBUTES || (attrs&FILE_ATTRIBUTE_DIRECTORY)){
        Log("TWITCH yt-dlp.exe missing in mod directory winerr=%lu",GetLastError());
        return false;
    }
    Log("TWITCH resolve started source=%s",sourceName.c_str());
    SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
    HANDLE rd=nullptr, wr=nullptr;
    if(!CreatePipe(&rd,&wr,&sa,0)){Log("TWITCH pipe failed winerr=%lu",GetLastError());return false;}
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
    if(!launched){DWORD e=GetLastError();CloseHandle(rd);Log("TWITCH yt-dlp launch failed winerr=%lu",e);return false;}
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
    if(timedOut){Log("TWITCH yt-dlp timeout (30s)");streamUrl.clear();return false;}
    if(rc!=0 || streamUrl.empty()){
        const char* why="unknown; check yt-dlp manually";
        if(result.find("offline")!=std::string::npos || result.find("not live")!=std::string::npos)why="offline";
        else if(result.find("Requested format is not available")!=std::string::npos)why="format unavailable";
        else if(result.find("Unable to download")!=std::string::npos)why="network or Twitch request failed";
        else if(result.find("HTTP Error 403")!=std::string::npos)why="HTTP 403";
        Log("TWITCH resolve failed rc=%lu reason=%s",rc,why);
        streamUrl.clear();return false;
    }
    sourceIsHls=true;
    Log("TWITCH live format resolved");
    return true;
}
static bool LoadBass(){
    HMODULE lib=LoadLibraryA((moduleDir+"\\bass.dll").c_str());
    if(!lib){Log("STREAM bass.dll load failure winerr=%lu",GetLastError());return false;}
    bassInit=reinterpret_cast<BASS_Init_t>(GetProcAddress(lib,"BASS_Init"));
    bassURL=reinterpret_cast<BASS_StreamCreateURL_t>(GetProcAddress(lib,"BASS_StreamCreateURL"));
    bassData=reinterpret_cast<BASS_ChannelGetData_t>(GetProcAddress(lib,"BASS_ChannelGetData"));
    bassInfo=reinterpret_cast<BASS_ChannelGetInfo_t>(GetProcAddress(lib,"BASS_ChannelGetInfo"));
    bassError=reinterpret_cast<BASS_ErrorGetCode_t>(GetProcAddress(lib,"BASS_ErrorGetCode"));
    bassStreamFree=reinterpret_cast<BASS_StreamFree_t>(GetProcAddress(lib,"BASS_StreamFree"));
    bassPluginLoad=reinterpret_cast<BASS_PluginLoad_t>(GetProcAddress(lib,"BASS_PluginLoad"));
    if(!bassInit||!bassURL||!bassData||!bassInfo||!bassError||!bassStreamFree){Log("STREAM BASS export missing");return false;}
    if(!bassInitialized){
        if(!bassInit(0,48000,0,nullptr,nullptr)){Log("STREAM BASS_Init error=%d",bassError());return false;}
        bassInitialized=true;
        if(bassPluginLoad){
            hlsPath=moduleDir+"\\basshls.dll";
            std::string aac=moduleDir+"\\bass_aac.dll";
            bassHlsPlugin=bassPluginLoad(hlsPath.c_str(),0);
            hlsLib=LoadLibraryA(hlsPath.c_str());
            bassAacPlugin=bassPluginLoad(aac.c_str(),0);
            Log("STREAM plugins basshls=%lu bass_aac=%lu",bassHlsPlugin,bassAacPlugin);
        }
    }
    if(sourceIsHls){
        if(!bassPluginLoad){Log("TWITCH BASS_PluginLoad unavailable");return false;}
        if(!hlsLib){Log("TWITCH basshls.dll load failed winerr=%lu",GetLastError());return false;}
        bassHlsURL=reinterpret_cast<BASS_HLS_StreamCreateURL_t>(hlsLib?GetProcAddress(hlsLib,"BASS_HLS_StreamCreateURL"):nullptr);
        if(!bassHlsURL){Log("TWITCH BASS_HLS_StreamCreateURL export missing in basshls.dll");return false;}
        Log("STREAM opening HLS source");
        bassStream=bassHlsURL(streamUrl.c_str(),BASS_STREAM_DECODE|BASS_SAMPLE_FLOAT,nullptr,nullptr);
    } else {
        Log("STREAM opening direct audio source");
        bassStream=bassURL(streamUrl.c_str(),0,BASS_STREAM_BLOCK|BASS_STREAM_DECODE|BASS_SAMPLE_FLOAT,nullptr,nullptr);
    }
    if(!bassStream){Log("STREAM URL open error=%d",bassError());return false;}
    BassInfo ci{};
    if(!bassInfo(bassStream,&ci) || (ci.chans!=1 && ci.chans!=2) || ci.freq<8000 || ci.freq>96000){Log("STREAM unsupported input format or info error");bassStreamFree(bassStream);bassStream=0;return false;}
    bassFreq=ci.freq; bassChans=ci.chans;
    Log("STREAM connected type=%s freq=%lu chans=%lu",sourceType.c_str(),bassFreq,bassChans);
    return true;
}
// Enumeration uses the Windows INI API, including section names.
static void LoadStations(){
    std::vector<char> sections(65536,0);
    DWORD count=GetPrivateProfileSectionNamesA(sections.data(),static_cast<DWORD>(sections.size()),iniFile.c_str());
    if(count>=static_cast<DWORD>(sections.size()-2))Log("MENU INI section list truncated");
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
    sourceName=s.name;sourceType=s.type;sourceInput=s.url;sourceGain=s.gain;
    Log("SOURCE switching to key=%s type=%s gain=%.2f",s.key.c_str(),s.type.c_str(),s.gain);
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
    LONG a=InterlockedCompareExchange(&activeStation,0,0);
    std::wstring text=L"Current: ";
    text+=(a>=0 && static_cast<size_t>(a)<stations.size())?Utf8ToWide(stations[a].name):L"none";
    text+=InterlockedCompareExchange(&sourceRequestSerial,0,0)>0 && !InterlockedCompareExchange(&streamReady,0,0)?L" (switch requested)":
          (InterlockedCompareExchange(&streamReady,0,0)?L" (connected)":L" (connecting...)");
    SetWindowTextW(statusLabel,text.c_str());
}
static void ChooseStation(){
    LRESULT i=SendMessageA(stationList,LB_GETCURSEL,0,0);
    if(i==LB_ERR || static_cast<size_t>(i)>=stations.size())return;
    if(i==InterlockedCompareExchange(&activeStation,0,0) && streamReady)return;
    InterlockedExchange(&requestedStation,static_cast<LONG>(i));
    InterlockedIncrement(&sourceRequestSerial);
    // Do NOT call StartStream() here — the decode worker owns BASS.
    // If it is blocked in bassData(), a separate watcher thread will
    // terminate it and restart; the UI must never touch the stream.
    Log("MENU request station=%s",stations[static_cast<size_t>(i)].key.c_str());
    SetWindowTextA(statusLabel,"Switching source...");
    Log("MENU F10 show=%d", InterlockedCompareExchange(&menuVisible,0,0) ? 1 : 0);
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
    if(!RegisterClassA(&cls)){Log("MENU RegisterClass failed=%lu",GetLastError());return 0;}
    HWND h=CreateWindowExA(WS_EX_TOPMOST|WS_EX_TOOLWINDOW,cls.lpszClassName,"Radio Stream - stations",
        WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX,100,100,450,365,nullptr,nullptr,inst,nullptr);
    if(!h){Log("MENU CreateWindow failed=%lu",GetLastError());return 0;}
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
static DWORD WINAPI DecodeWorker(void*){
    // Only this worker touches the stream. Requests during a blocking network
    // read take effect when that read returns (never free BASS on the UI thread).
    int appliedSerial=-1;
    for(;;){
        LONG serial=InterlockedCompareExchange(&sourceRequestSerial,0,0);
        LONG selection=InterlockedCompareExchange(&requestedStation,0,0);
        if(serial!=appliedSerial && selection>=0 && static_cast<size_t>(selection)<stations.size()){
            SetSource(selection);
            InterlockedExchange(&activeStation,selection);
            appliedSerial=serial;
            if(!WritePrivateProfileStringA("RadioStream","ActiveSource",stations[selection].key.c_str(),iniFile.c_str()))
                Log("MENU failed to save ActiveSource winerr=%lu",GetLastError());
        }
        if(selection>=0 && static_cast<size_t>(selection)<stations.size() &&
           appliedSerial==InterlockedCompareExchange(&sourceRequestSerial,0,0) &&
           ResolveSource() && LoadBass()){
            if(appliedSerial==InterlockedCompareExchange(&sourceRequestSerial,0,0))break;
            bassStreamFree(bassStream);bassStream=0;
            continue;
        }
        Sleep(1000);
    }
    pcmBus.reset();
    InterlockedExchange(&streamReady,1);
    // Stateful linear resampler: accept either 44.1 or 48 kHz MP3 and deliver 48 kHz PCM.
    std::vector<float> src(4096*2);
    std::vector<short> dst(9600*2);
    double next=0.0;
    unsigned long long inputBase=0;
    float previousL=0,previousR=0;
    bool havePrevious=false;
    DWORD noDataSince=0;
    ULONGLONG paceUntil=GetTickCount64();
    for(;;){
        LONG serial=InterlockedCompareExchange(&sourceRequestSerial,0,0);
        LONG selected=InterlockedCompareExchange(&requestedStation,0,0);
        if(serial!=appliedSerial && selected>=0 && static_cast<size_t>(selected)<stations.size()){
            InterlockedExchange(&streamReady,0);
            if(bassStream){bassStreamFree(bassStream);bassStream=0;}
            SetSource(selected);
            InterlockedExchange(&activeStation,selected);
            appliedSerial=serial;
            if(sourceRequestSerial==serial)InterlockedExchange(&requestedStation,-1);
            pcmBus.reset();
            next=0.0;inputBase=0;havePrevious=false;noDataSince=0;
            paceUntil=GetTickCount64();
            // Persist selection; avoid rewriting entire INI.
            if(!WritePrivateProfileStringA("RadioStream","ActiveSource",stations[selected].key.c_str(),iniFile.c_str()))
                Log("MENU failed to save ActiveSource winerr=%lu",GetLastError());
        }
        if (!bassStream) {
            if(selected<0)Sleep(1000);
            if (!ResolveSource() || !LoadBass()) continue;
            if(appliedSerial!=InterlockedCompareExchange(&sourceRequestSerial,0,0)){
                bassStreamFree(bassStream);bassStream=0;continue;
            }
            next=0.0; inputBase=0; havePrevious=false;noDataSince=0;
            paceUntil=GetTickCount64();
            pcmBus.reset();
            InterlockedExchange(&streamReady,1);
            Log("STREAM opened freq=%lu chans=%lu type=%s",bassFreq,bassChans,sourceType.c_str());
        }
        // BASS URL BLOCK mode waits for network data; only this worker calls BASS.
        DWORD got=bassData(bassStream,src.data(),4096*bassChans*sizeof(float));
        if(got==0 || got==0xFFFFFFFF){
            if(!noDataSince)noDataSince=GetTickCount();
            DWORD elapsed=GetTickCount()-noDataSince;
            // A zero return can be a brief network underrun; do not reconnect on it.
            // -1 is an actual BASS error, but give buffering a short grace period.
            DWORD grace=(got==0)?10000:2000;
            if(elapsed<grace){Sleep(60);continue;}
            Log("STREAM stalled %lu ms error=%d got=%lu; reconnecting",elapsed,bassError(),got);
            InterlockedExchange(&streamReady,0);
            if(bassStream){bassStreamFree(bassStream);bassStream=0;}
            pcmBus.reset();
            Sleep(1500);
            // Reconnect is handled by the !bassStream branch above.
            InterlockedIncrement(&reconnectCount);
            noDataSince=0;
            continue;
        }
        noDataSince=0;
        InterlockedIncrement(&decodeCalls);
        InterlockedExchangeAdd(&decodedBytes,static_cast<LONG>(got));
        size_t frames=got/(sizeof(float)*bassChans);
        if(!frames)continue;
        size_t written=0;
        const double step=static_cast<double>(bassFreq)/48000.0;
        double end=static_cast<double>(inputBase+frames-1);
        if(!havePrevious){previousL=src[0];previousR=bassChans==2?src[1]:src[0];havePrevious=true;next=static_cast<double>(inputBase);}
        while(next<end && written<dst.size()/2){
            double rel=next-static_cast<double>(inputBase);
            long j=static_cast<long>(std::floor(rel));
            float aL,aR,bL,bR;
            if(j<0){aL=previousL;aR=previousR;bL=src[0];bR=bassChans==2?src[1]:src[0];}
            else {aL=src[j*bassChans];aR=bassChans==2?src[j*bassChans+1]:aL;
                  bL=src[(j+1)*bassChans];bR=bassChans==2?src[(j+1)*bassChans+1]:bL;}
            float frac=static_cast<float>(rel-j),l=aL+(bL-aL)*frac,rr=aR+(bR-aR)*frac;
            // Decode-only stream: gain is applied to PCM, not BASS playback volume.
            const float gain=sourceGain;
            dst[written*2]=static_cast<short>(std::max(-32768.0f,std::min(32767.0f,l*gain*32767.0f)));
            dst[written*2+1]=static_cast<short>(std::max(-32768.0f,std::min(32767.0f,rr*gain*32767.0f)));
            written++;next+=step;
        }
        previousL=src[(frames-1)*bassChans];previousR=bassChans==2?src[(frames-1)*bassChans+1]:previousL;
        inputBase+=frames;
pcmBus.put(reinterpret_cast<BYTE*>(dst.data()),written*4);
        // BASS can decode much faster than real time. Without pacing, the
        // circular timeline outruns GTA and every reader repeatedly resyncs.
        // Keep the producer close to live speed while still allowing a small
        // preroll when the game has not opened a reader yet.
        size_t queued=pcmBus.buffered();
        const size_t prerollBytes=48000*4*10; // 10 seconds behind live
        // Wait for the buffer to fill to preroll before releasing realtime pacing.
        if(queued < prerollBytes){
            Sleep(5);
            continue;
        }
        // Pace to realtime 48 kHz: one 1 ms sleep per 4800 bytes (10 ms of audio).
        {
            ULONGLONG now=GetTickCount64();
            static ULONGLONG lastPace=0;
            if(lastPace==0)lastPace=now;
            ULONGLONG target=lastPace + static_cast<ULONGLONG>(written)*1000ULL/48000ULL;
            if(target>now){
                ULONGLONG wait=target-now;
                Sleep(static_cast<DWORD>(wait>250?250:wait));
                lastPace=target;
            }else{
                lastPace=now;
            }
        }
    }
}
static void StartStream(){
    if(InterlockedCompareExchange(&streamStarted,1,0)!=0)return;
    HANDLE thread=CreateThread(nullptr,0,DecodeWorker,nullptr,0,nullptr);
    if(thread)CloseHandle(thread);else {InterlockedExchange(&streamStarted,0);Log("STREAM CreateThread failed winerr=%lu",GetLastError());}
}

// WM_MEDIA_TYPE layout from wmsdkidl.h (x86):
// GUID, GUID, BOOL, BOOL, ULONG, GUID, IUnknown*, ULONG, BYTE*.
// The pUnk field is essential: without it cbFormat/pbFormat are read at
// the wrong offsets and cbFormat appears as zero.
struct MediaType {
    GUID major, subtype;
    BOOL fixedSize, temporalCompression;
    ULONG sampleSize;
    GUID formatType;
    void* pUnk;  // IUnknown*; only its size/layout is needed here
    ULONG formatSize;
    BYTE* format;
};
static_assert(sizeof(MediaType) == 72, "Build x86, not x64");
static MakeReader makeOriginal = nullptr;
static ReaderOpen openOriginal = nullptr;
static ReaderNext nextOriginal = nullptr;
static HANDLE logHandle = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION logLock;
static volatile LONG sampleCount = 0;
static void* volatile userReaders[32]{};
static volatile LONG userReaderCount = 0;
static void Log(const char* fmt, ...) {
    if (logHandle == INVALID_HANDLE_VALUE) return;
    char text[1650]{};
    va_list ap; va_start(ap, fmt);
    vsnprintf_s(text, sizeof(text), _TRUNCATE, fmt, ap);
    va_end(ap);
    char line[1800]{};
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "T+%lu tid=%lu %s\r\n", GetTickCount(), GetCurrentThreadId(), text);
    if (n <= 0) return;
    EnterCriticalSection(&logLock);
    DWORD written = 0;
    WriteFile(logHandle, line, static_cast<DWORD>(n), &written, nullptr);
    LeaveCriticalSection(&logLock);
}
static std::string Utf8(LPCWSTR path) {
    if (!path) return "(null)";
    int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0 || n > 1400) return "(invalid/long path)";
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, path, -1, &out[0], n, nullptr, nullptr);
    out.pop_back(); return out;
}
static bool IsUserReader(void* reader) {
    for (LONG i = 0; i < userReaderCount && i < 32; ++i)
        if (userReaders[i] == reader) return true;
    return false;
}
static void RegisterUserReader(void* reader, LPCWSTR path) {
    if (!reader || !path || !wcsstr(path, L"User Music")) return;
    for (LONG i = 0; i < userReaderCount && i < 32; ++i)
        if (userReaders[i] == reader) return;
    LONG slot = InterlockedIncrement(&userReaderCount) - 1;
    if (slot >= 0 && slot < 32) {
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&userReaders[slot]), reader);
        Log("STREAM TARGET #%ld reader=%p path=%s", slot + 1, reader, Utf8(path).c_str());
    }
}
static void DescribeFormat(void* reader) {
    auto table = *reinterpret_cast<void***>(reader);
    auto countFn = reinterpret_cast<GetOutputCount>(table[14]);
    auto propsFn = reinterpret_cast<GetOutputProps>(table[15]);
    DWORD count = 0;
    HRESULT hr = countFn(reader, &count);
    Log("GetOutputCount hr=0x%08lX count=%lu", static_cast<unsigned long>(hr), count);
    if (FAILED(hr) || count > 16) return;
    for (DWORD i=0; i<count; ++i) {
        void* props = nullptr;
        hr = propsFn(reader, i, &props);
        if (FAILED(hr) || !props) { Log("GetOutputProps(%lu) hr=0x%08lX",i,static_cast<unsigned long>(hr)); continue; }
        auto vt = *reinterpret_cast<void***>(props);
        auto mediaFn = reinterpret_cast<GetMediaType>(vt[4]);
        auto release = reinterpret_cast<Release>(vt[2]);
        DWORD length=0;
        hr = mediaFn(props, nullptr, &length);
        if (length >= sizeof(MediaType) && length <= 8192) {
            std::vector<BYTE> storage(length);
            hr = mediaFn(props, storage.data(), &length);
            if (SUCCEEDED(hr) && length >= sizeof(MediaType)) {
                auto mt = reinterpret_cast<const MediaType*>(storage.data());
                Log("output=%lu subtype=%08lX format=%08lX formatBytes=%lu", i,
                    static_cast<unsigned long>(mt->subtype.Data1), static_cast<unsigned long>(mt->formatType.Data1), mt->formatSize);
                // WM_MEDIA_TYPE may point inside the allocated output buffer. Only dereference within it.
                auto start = reinterpret_cast<ULONG_PTR>(storage.data());
                auto end = start + storage.size();
                auto ptr = reinterpret_cast<ULONG_PTR>(mt->format);
                if (ptr >= start && ptr <= end && mt->formatSize >= 16 && mt->formatSize <= end - ptr) {
                    const BYTE* wave = mt->format;
                    WORD tag=0, channels=0, bits=0, align=0;
                    DWORD rate=0;
                    memcpy(&tag,wave,2); memcpy(&channels,wave+2,2);
                    memcpy(&rate,wave+4,4); memcpy(&align,wave+12,2); memcpy(&bits,wave+14,2);
                    Log("output=%lu waveTag=%u channels=%u rate=%lu bits=%u align=%u", i,tag,channels,rate,bits,align);
                }
            }
        }
        Log("GetMediaType(%lu) hr=0x%08lX bytes=%lu", i, static_cast<unsigned long>(hr), length);
        release(props);
    }
}
static HRESULT STDMETHODCALLTYPE OpenProbe(void* reader, LPCWSTR path) {
    Log("Open reader=%p path=%s caller=%p", reader, Utf8(path).c_str(), _ReturnAddress());
    HRESULT hr = openOriginal(reader, path);
    Log("Open result=0x%08lX reader=%p", static_cast<unsigned long>(hr), reader);
    if (SUCCEEDED(hr)) {
        DescribeFormat(reader);
        RegisterUserReader(reader, path);
        if (path && wcsstr(path,L"User Music")) pcmBus.registerReader(reader);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE NextProbe(void* reader, WORD stream, void** sample,
    ULONGLONG* sampleTime, ULONGLONG* duration, DWORD* flags, DWORD* output, WORD* actualStream) {
    HRESULT hr = nextOriginal(reader, stream, sample, sampleTime, duration, flags, output, actualStream);
    LONG number = InterlockedIncrement(&sampleCount);
    if (SUCCEEDED(hr) && sample && *sample) {
        // INSSBuffer vtable: IUnknown 0-2; GetLength 3, SetLength 4,
        // GetMaxLength 5, GetBuffer 6, GetBufferAndLength 7.
        auto table = *reinterpret_cast<void***>(*sample);
        auto getData = reinterpret_cast<GetBufferAndLength>(table[7]);
        BYTE* data=nullptr; DWORD length=0;
        HRESULT bufferHr = getData(*sample,&data,&length);
        // Replace the sample with decoded stream PCM. Length and timestamps stay unchanged.
if (IsUserReader(reader) && (!output || *output == 0) && SUCCEEDED(bufferHr) && data && length > 0 && length <=192000 && length % 4 == 0) {
            memset(data, 0, length); // underrun = silence, never block the game audio thread
            bool resynced=false;
            uint64_t gt=sampleTime?*sampleTime:0;
            size_t got = streamReady ? pcmBus.get(reader,data,length,resynced,gt) : 0;
            if(got<length) memset(data+got,0,length-got);
            if(resynced)InterlockedIncrement(&resyncCount);
            // PAUSE detector: if the game time did not advance since the last
            // sample for this reader, the game is paused (or stalled). Log it
            // once per reader so the log shows the pause, not just the resync.
            {
                static thread_local uint64_t lastTime[32]={0};
                static thread_local void* lastReader[32]={nullptr};
                int slot=-1;
                for(int i=0;i<32;i++){if(lastReader[i]==reader){slot=i;break;}}
                if(slot<0){for(int i=0;i<32;i++){if(!lastReader[i]){slot=i;lastReader[i]=reader;break;}}}
                if(slot>=0){
                    if(lastTime[slot]!=0 && gt!=0 && gt==lastTime[slot]){
                        Log("PAUSE reader=%p time=%llu lastTime=%llu",reader,gt,lastTime[slot]);
                    }
                    lastTime[slot]=gt;
                }
            }
            if (number <= 50 || number %500 == 0 || resynced) Log("STREAM injected reader=%p bytes=%lu filled=%zu decodeCalls=%ld decodedBytes=%ld reconnects=%ld resyncs=%ld sample=%ld time=%llu",reader,length,got,decodeCalls,decodedBytes,reconnectCount,resyncCount,number,gt);
        }
// Pause detector: if the game time for this reader did not advance
        // between two consecutive successful samples, the game is paused
        // (or seeking). Log it once per reader so the log shows the pause
        // without spamming every4608-byte block.
        // Only when sampleTime is actually provided and non-zero.
        if (IsUserReader(reader) && sampleTime && *sampleTime) {
            static thread_local uint64_t lastTimeForReader[32]={0};
            static thread_local void* lastReader[32]={nullptr};
            int slot=-1;
            for(int i=0;i<32;i++){if(lastReader[i]==reader){slot=i;break;}}
            if(slot<0){for(int i=0;i<32;i++){if(!lastReader[i]){slot=i;lastReader[i]=reader;break;}}}
            if(slot>=0){
                if(lastTimeForReader[slot]==*sampleTime && *sampleTime!=0){
                    Log("PAUSE reader=%p time=%llu lastTime=%llu",reader,*sampleTime,lastTimeForReader[slot]);
                }
                lastTimeForReader[slot]=*sampleTime;
            }
        }
        if (number <= 12 || number % 500 == 0) {
        BOOL compressed=FALSE;
        HRESULT modeHr = reinterpret_cast<GetReadStreamSamples>((*reinterpret_cast<void***>(reader))[11])(reader,stream,&compressed);
        Log("sample=%ld reader=%p stream=%u output=%lu time=%llu len=%lu bufferHr=%08lX compressed=%d modeHr=%08lX",
            number,reader,stream,output ? *output : 0,sampleTime ? *sampleTime : 0ULL,length,
            static_cast<unsigned long>(bufferHr),compressed,static_cast<unsigned long>(modeHr));
        }
    } else if (number <= 12) Log("sample=%ld hr=0x%08lX",number,static_cast<unsigned long>(hr));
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
    Log("WMCreateSyncReader hr=0x%08lX reader=%p",static_cast<unsigned long>(hr),reader ? *reader : nullptr);
    if (SUCCEEDED(hr) && reader && *reader) {
        auto table = *reinterpret_cast<void***>(*reader);
        if (!openOriginal) Log("Open hook=%d",Patch(&table[3],reinterpret_cast<void*>(&OpenProbe),reinterpret_cast<void**>(&openOriginal)));
        if (!nextOriginal) Log("GetNextSample hook=%d",Patch(&table[7],reinterpret_cast<void*>(&NextProbe),reinterpret_cast<void**>(&nextOriginal)));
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
    std::string logFile=moduleDir+"\\RadioStream.log";
    InitializeCriticalSection(&logLock);
    logHandle=CreateFileA(logFile.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(logHandle==INVALID_HANDLE_VALUE)return 0;
    iniFile=moduleDir+"\\RadioStream.ini";
    LoadStations();
    char active[128]{};
    GetPrivateProfileStringA("RadioStream","ActiveSource","",active,sizeof(active),iniFile.c_str());
    for(size_t i=0;i<stations.size();++i)
        if(!_stricmp(stations[i].key.c_str(),active)){InterlockedExchange(&activeStation,static_cast<LONG>(i));break;}
    LONG index=InterlockedCompareExchange(&activeStation,0,0);
    if(index>=0 && static_cast<size_t>(index)<stations.size()){
        SetSource(index);
        InterlockedExchange(&requestedStation,index);
        StartStream();
    }else Log("SOURCE no valid ActiveSource in %s (open F10 to choose)",iniFile.c_str());
    Log("RadioStream: stations=%zu active=%s",stations.size(),active);
    HANDLE menu=CreateThread(nullptr,0,MenuWorker,context,0,nullptr);
    if(menu)CloseHandle(menu);else Log("MENU CreateThread failed winerr=%lu",GetLastError());
    Log("WMCreateSyncReader IAT hooked=%d",HookGameImport(GetModuleHandleW(nullptr)));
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

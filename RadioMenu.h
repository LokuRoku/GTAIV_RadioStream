#pragma once

#include <d3d9.h>
#include <array>
#include <memory>
#pragma comment(lib, "Gdi32.lib")

namespace radio_menu {

constexpr int panelWidth=512, panelHeight=432;
constexpr int firstRow=65, rowHeight=36, visibleRows=8;

struct ListSelection {
    int selected=0, first=0;

    void MoveTo(int index,int count){
        selected=std::clamp(index,0,std::max(0,count-1));
        first=std::clamp(first,0,std::max(0,count-visibleRows));
        if(selected<first)first=selected;
        if(selected>=first+visibleRows)first=selected-visibleRows+1;
    }
};

// Optional per-process telemetry for diagnosing the menu without writing log files.
enum class Event : size_t { loaded, importHook, factory, deviceSlot, deviceHook, inputHook,
                            present, f10, draw, drawError, wrapperFound, realDevice, swapHook,
                            swapCallback, deviceCallback, wheelSteps, escapeClosed, count };
#ifdef RADIOSTREAM_MENU_DIAGNOSTICS
static LONG* telemetry=nullptr;
static HANDLE telemetryMapping=nullptr;
static void InitializeTelemetry(){
    wchar_t name[64]{};
    swprintf_s(name,L"Local\\RadioStreamMenu-%lu",GetCurrentProcessId());
    const auto size=static_cast<DWORD>(sizeof(LONG)*static_cast<size_t>(Event::count));
    telemetryMapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,size,name);
    if(telemetryMapping)
        telemetry=static_cast<LONG*>(MapViewOfFile(telemetryMapping,FILE_MAP_WRITE,0,0,size));
}
static void Record(Event event){
    if(telemetry)InterlockedIncrement(&telemetry[static_cast<size_t>(event)]);
}
#else
static void InitializeTelemetry(){}
static void Record(Event){}
#endif

enum class Input { open, up, down, pageUp, pageDown, home, end, connect };
static std::atomic<bool> visible{false};
static std::atomic<bool> phoneConfirmed{false};
static std::atomic<ULONGLONG> openRequest{0};
static std::atomic<ULONGLONG> lastDraw{0};
static std::atomic<HWND> gameWindow{nullptr};

static bool GameInForeground(){
    const HWND game=gameWindow.load();
    return game && GetForegroundWindow()==game;
}

static bool CapturingInput(){
    const auto tick=lastDraw.load();
    return visible.load() && tick && GetTickCount64()-tick<500 && GameInForeground();
}
static std::atomic<WNDPROC> previousWindowProc{nullptr};
static bool consumeEscapeUp=false; // Window thread only.
static std::mutex inputLock;
static std::array<Input,64> inputs{};
static size_t inputCount=0;
static int wheelRemainder=0;
static ULONGLONG wheelTick=0;
static bool wheelFromGame=false;
static ListSelection selection;
static std::vector<std::wstring> labels;

static void Queue(Input input){
    std::lock_guard<std::mutex> guard(inputLock);
    if(input==Input::open){inputCount=0;wheelRemainder=0;wheelTick=0;}
    if(inputCount<inputs.size())inputs[inputCount++]=input;
}

static void ScrollWheel(LONG delta,bool fromGame=false){
    if(!delta)return;
    std::lock_guard<std::mutex> guard(inputLock);
    if(!CapturingInput())return;
    // Both routes can report the same notch. Keep one source per burst.
    const ULONGLONG now=GetTickCount64();
    if(wheelTick && wheelFromGame!=fromGame && now-wheelTick<150)return;
    if(wheelFromGame!=fromGame)wheelRemainder=0;
    wheelFromGame=fromGame;
    wheelTick=now;
    wheelRemainder+=std::clamp(delta,-12L*WHEEL_DELTA,12L*WHEEL_DELTA);
    const int steps=wheelRemainder/WHEEL_DELTA;
    wheelRemainder%=WHEEL_DELTA;
    for(int i=0;i<std::abs(steps) && inputCount<inputs.size();++i){
        inputs[inputCount++]=steps>0?Input::up:Input::down;
        Record(Event::wheelSteps);
    }
}

static void CloseMenu(){
    openRequest.store(0);
    visible.store(false);
    phoneConfirmed.store(false);
    std::lock_guard<std::mutex> guard(inputLock);
    inputCount=0;
    wheelRemainder=0;
}

static void ToggleMenu(){
    Record(Event::f10);
    if(visible.load() || openRequest.load())CloseMenu();
    else openRequest.store(GetTickCount64());
}
// Steam CE 1.2.0.59. CODE_WANTS_MOBILE_PHONE_REMOVED reads a bitmask.
// The game's phone update advances request 4 to 8, then expires 8 on its
// next pass. Check both operations and all three relocated references.
static bool MatchesPhoneUpdate(uintptr_t flags,const BYTE* query,const BYTE* update){
    constexpr BYTE test[]={0x8B,0x44,0x24,4,0x33,0xC9,0x39,0x0D};
    constexpr BYTE result[]={0x8B,0,0x0F,0x95,0xC1,0x89,8,0xC3};
    constexpr BYTE expire[]={0xA8,8,0x74,8,0x83,0xE0,0xF7,0xA3};
    constexpr BYTE advance[]={0xA8,4,0x74,0x1A,0x83,0xE0,0xFB,0x83,0xC8,8,0x6A,0,0xA3};
    return !memcmp(query,test,sizeof(test)) && !memcmp(query+8,&flags,sizeof(flags)) &&
           !memcmp(query+12,result,sizeof(result)) && !memcmp(update,expire,sizeof(expire)) &&
           !memcmp(update+8,&flags,sizeof(flags)) && !memcmp(update+12,advance,sizeof(advance)) &&
           !memcmp(update+25,&flags,sizeof(flags));
}

static volatile LONG* FindPhoneRequests(HMODULE game){
    if(!FindPauseQuery(game))return nullptr;
    const auto base=reinterpret_cast<uintptr_t>(game);
    const uintptr_t flags=base+0x14B6ED8;
    BYTE query[20]{},update[29]{};
    if(!ReadGameState(base+0x1E6F60,query) || !ReadGameState(base+0x1BFC76,update) ||
       !MatchesPhoneUpdate(flags,query,update))return nullptr;
    MEMORY_BASIC_INFORMATION memory{};
    if(!VirtualQuery(reinterpret_cast<void*>(flags),&memory,sizeof(memory)) ||
       memory.AllocationBase!=game || memory.Type!=MEM_IMAGE || memory.State!=MEM_COMMIT ||
       (memory.Protect!=PAGE_READWRITE && memory.Protect!=PAGE_WRITECOPY))return nullptr;
    return reinterpret_cast<volatile LONG*>(flags);
}

static bool RequestPhoneHide(volatile LONG* flags){
    if(!flags || !CapturingInput())return false;
    // Never clear a request owned by the game. Stop renewing on close.
    InterlockedOr(flags,4);
    return true;
}

// The script checks player state on GTA's tick. No GTA native calls on
// the window, audio or graphics threads. 0 = idle, 1 = pending, 2 = drawn.
#pragma comment(linker, "/EXPORT:RadioStreamMenuV1=_RadioStreamMenuV1@4")
extern "C" int WINAPI RadioStreamMenuV1(int decision){
    if(!visible.load() && !openRequest.load())return 0;
    if(decision<0 || !GameInForeground()){
        CloseMenu();
        return 0;
    }
    // GTA IV reports wheel up as negative, unlike WM_MOUSEWHEEL.
    if(decision==2 || decision==3){
        ScrollWheel(decision==2?WHEEL_DELTA:-WHEEL_DELTA,true);
        return CapturingInput()?2:1;
    }
    if(decision==4){
        static auto* const flags=FindPhoneRequests(GetModuleHandleW(nullptr));
        return RequestPhoneHide(flags)?4:0;
    }
    if(decision==5 || decision==6){
        phoneConfirmed.store(decision==5 && CapturingInput());
        return 0;
    }
    const auto request=openRequest.load();
    if(request){
        if(GetTickCount64()-request>1000){CloseMenu();return 0;}
        if(decision==1 && openRequest.exchange(0)){
            Queue(Input::open);
            lastDraw.store(0);
            visible.store(true);
        }
        return 1;
    }
    return CapturingInput()?2:1;
}

static LRESULT CALLBACK WindowProc(HWND hwnd,UINT message,WPARAM key,LPARAM detail){
    if(message==WM_KILLFOCUS || message==WM_DESTROY || (message==WM_ACTIVATEAPP && !key)){
        CloseMenu();
        consumeEscapeUp=false;
    }
    if((message==WM_KEYDOWN || message==WM_KEYUP || message==WM_SYSKEYDOWN || message==WM_SYSKEYUP)
       && hwnd==gameWindow.load() && GameInForeground()){
        const bool down=message==WM_KEYDOWN || message==WM_SYSKEYDOWN;
        const bool repeat=(static_cast<ULONG_PTR>(detail)&(1UL<<30))!=0;
        const bool alt=(static_cast<ULONG_PTR>(detail)&(1UL<<29))!=0;
        if(key==VK_F10 && !alt){
            if(down && !repeat)ToggleMenu();
            return 0;
        }
        if(key==VK_ESCAPE && consumeEscapeUp){
            if(!down){consumeEscapeUp=false;return 0;}
            if(repeat)return 0;
            consumeEscapeUp=false;
        }
        if(CapturingInput() && !alt){
            switch(key){
            case VK_ESCAPE:
                if(down){
                    consumeEscapeUp=true;
                    Record(Event::escapeClosed);
                    CloseMenu();
                }
                return 0;
            case VK_OEM_4: // [
            case VK_UP: if(down)Queue(Input::up); return 0;
            case VK_OEM_6: // ]
            case VK_DOWN: if(down)Queue(Input::down); return 0;
            case VK_PRIOR: if(down)Queue(Input::pageUp); return 0;
            case VK_NEXT: if(down)Queue(Input::pageDown); return 0;
            case VK_HOME: if(down)Queue(Input::home); return 0;
            case VK_END: if(down)Queue(Input::end); return 0;
            case VK_RETURN: if(down && !repeat)Queue(Input::connect); return 0;
            default: break;
            }
        }
    }
    if(message==WM_MOUSEWHEEL && CapturingInput()){
        ScrollWheel(GET_WHEEL_DELTA_WPARAM(key));
        return 0;
    }
    if(message==WM_CHAR && (key==VK_RETURN || key==VK_ESCAPE) && CapturingInput())return 0;
    const auto previous=previousWindowProc.load();
    if(message==WM_NCDESTROY){
        HWND expected=hwnd;
        gameWindow.compare_exchange_strong(expected,nullptr);
    }
    return previous?CallWindowProcW(previous,hwnd,message,key,detail)
                   :DefWindowProcW(hwnd,message,key,detail);
}

static void AttachInput(HWND hwnd){
    static std::mutex attachLock;
    std::lock_guard<std::mutex> guard(attachLock);
    DWORD pid=0;
    if(!hwnd || gameWindow || !GetWindowThreadProcessId(hwnd,&pid) || pid!=GetCurrentProcessId())return;
    // Keep the existing subclass in the chain, including installed game mods.
    auto previous=reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd,GWLP_WNDPROC));
    if(!previous)return;
    previousWindowProc.store(previous);
    const auto replaced=SetWindowLongPtrW(hwnd,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(&WindowProc));
    if(replaced){
        previousWindowProc.store(reinterpret_cast<WNDPROC>(replaced));
        gameWindow=hwnd;
        Record(Event::inputHook);
    }
}

static void ApplyInput(int active){
    std::array<Input,64> pending{};
    size_t count=0;
    {
        std::lock_guard<std::mutex> guard(inputLock);
        count=inputCount;
        std::copy_n(inputs.begin(),count,pending.begin());
        inputCount=0;
    }
    const int total=static_cast<int>(labels.size());
    for(size_t i=0;i<count;++i){
        int next=selection.selected;
        switch(pending[i]){
        case Input::open: next=active; break;
        case Input::up: --next; break;
        case Input::down: ++next; break;
        case Input::pageUp: next-=visibleRows; break;
        case Input::pageDown: next+=visibleRows; break;
        case Input::home: next=0; break;
        case Input::end: next=total-1; break;
        case Input::connect:
            if(total){
                RequestStation(selection.selected);
                StartStream();
            }
            break;
        }
        selection.MoveTo(next,total);
    }
}

struct PanelBitmap {
    HDC dc=nullptr;
    HBITMAP bitmap=nullptr;
    HGDIOBJ originalBitmap=nullptr;
    HFONT titleFont=nullptr, rowFont=nullptr, hintFont=nullptr;
    void* pixels=nullptr;
    int width=0, height=0;

    ~PanelBitmap(){
        if(originalBitmap)SelectObject(dc,originalBitmap);
        if(bitmap)DeleteObject(bitmap);
        if(titleFont)DeleteObject(titleFont);
        if(rowFont)DeleteObject(rowFont);
        if(hintFont)DeleteObject(hintFont);
        if(dc)DeleteDC(dc);
    }

    bool Initialize(int pixelWidth,int pixelHeight){
        BITMAPINFO info{};
        info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth=width=pixelWidth;
        height=pixelHeight;
        info.bmiHeader.biHeight=-height;
        info.bmiHeader.biPlanes=1;
        info.bmiHeader.biBitCount=32;
        info.bmiHeader.biCompression=BI_RGB;
        dc=CreateCompatibleDC(nullptr);
        if(!dc)return false;
        bitmap=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
        if(!bitmap)return false;
        originalBitmap=SelectObject(dc,bitmap);
        if(!originalBitmap || originalBitmap==HGDI_ERROR){originalBitmap=nullptr;return false;}
        if(!SetMapMode(dc,MM_ANISOTROPIC) ||
           !SetWindowExtEx(dc,panelWidth,panelHeight,nullptr) ||
           !SetViewportExtEx(dc,width,height,nullptr))return false;
        auto font=[](int height,int weight){
            return CreateFontW(-height,0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,
                               DEFAULT_PITCH,L"Arial");
        };
        titleFont=font(30,FW_BOLD);
        rowFont=font(19,FW_BOLD);
        hintFont=font(14,FW_NORMAL);
        SetBkMode(dc,TRANSPARENT);
        return true;
    }

    void Fill(RECT rect,COLORREF color){
        SetDCBrushColor(dc,color);
        FillRect(dc,&rect,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }

    void Text(const wchar_t* text,RECT rect,HFONT font,COLORREF color,UINT align=DT_LEFT){
        HGDIOBJ previous=font?SelectObject(dc,font):nullptr;
        const UINT format=align|DT_NOPREFIX|DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS;
        RECT shadow=rect;
        OffsetRect(&shadow,1,1);
        SetTextColor(dc,RGB(0,0,0));
        DrawTextW(dc,text,-1,&shadow,format);
        SetTextColor(dc,color);
        DrawTextW(dc,text,-1,&rect,format);
        if(previous)SelectObject(dc,previous);
    }

    void Paint(int active,int requested,bool ready,bool whiteMatte,bool arrows){
        constexpr COLORREF light=RGB(221,221,221), muted=RGB(162,162,162), accent=RGB(255,168,26);
        Fill({0,0,panelWidth,panelHeight},RGB(0,0,0));
        // Two mattes recover antialiased glyph coverage and body translucency.
        const BYTE gray=whiteMatte?101:32;
        Fill({3,55,509,367},RGB(gray,gray,gray));
        Text(L"Online Radio",{20,8,490,49},titleFont,accent);
        Fill({3,54,509,55},RGB(112,112,112));
        const int total=static_cast<int>(labels.size());
        for(int row=0;row<visibleRows && selection.first+row<total;++row){
            const int index=selection.first+row, y=firstRow+row*rowHeight;
            if(index==selection.selected){
                Fill({14,y,479,y+rowHeight-2},RGB(29,29,29));
                Fill({14,y,17,y+rowHeight-2},accent);
            }
            const wchar_t* state=index==requested?L"Switching":index==active?(ready?L"On air":L"Buffering"):L"";
            Text(labels[index].c_str(),{25,y,*state?361:467,y+rowHeight-2},rowFont,index==selection.selected?accent:light);
            Text(state,{364,y,467,y+rowHeight-2},hintFont,accent,DT_RIGHT);
        }
        if(!total)Text(L"No stations configured",{24,65,476,106},rowFont,muted);
        if(total>visibleRows){
            constexpr int track=visibleRows*rowHeight-2;
            const int thumb=std::max(16,track*visibleRows/total);
            const int top=firstRow+(track-thumb)*selection.first/(total-visibleRows);
            Fill({487,firstRow,492,firstRow+track},RGB(78,78,78));
            Fill({487,top,492,top+thumb},accent);
        }
        Fill({20,366,492,367},RGB(78,78,78));
        Text(arrows?L"Up / Down  or  wheel     Enter  Tune     F10 / Esc  Close":
                    L"[ / ]  or  wheel     Enter  Tune     F10 / Esc  Close",
             {20,375,492,420},hintFont,muted);
        GdiFlush();
    }
};

static std::mutex graphicsLock;
static IDirect3DTexture9* panelTexture=nullptr;
static IDirect3DDevice9* textureDevice=nullptr;
static std::unique_ptr<PanelBitmap> panel;
static UINT textureWidth=0,textureHeight=0;

static UINT TextureExtent(UINT size){
    UINT extent=1;
    while(extent<size)extent*=2;
    return extent;
}

static void ReleaseTexture(){
    if(panelTexture)panelTexture->Release();
    panelTexture=nullptr;
    textureDevice=nullptr;
}

static bool PrepareTexture(IDirect3DDevice9* device,int width,int height,int active,int requested,bool ready){
    static int lastSelection=-1,lastFirst=-1,lastActive=-2,lastRequest=-2;
    static bool lastReady=false,lastArrows=false;
    const bool arrows=phoneConfirmed.load();
    if(textureDevice!=device)ReleaseTexture();
    if(!panel || panel->width!=width || panel->height!=height){
        ReleaseTexture();
        auto bitmap=std::make_unique<PanelBitmap>();
        if(!bitmap->Initialize(width,height))return false;
        panel=std::move(bitmap);
    }
    if(panelTexture && selection.selected==lastSelection && selection.first==lastFirst &&
       active==lastActive && requested==lastRequest && ready==lastReady && arrows==lastArrows)return true;
    if(!panelTexture){
        textureWidth=TextureExtent(width);
        textureHeight=TextureExtent(height);
        if(FAILED(device->CreateTexture(textureWidth,textureHeight,1,D3DUSAGE_DYNAMIC,
                                        D3DFMT_A8R8G8B8,D3DPOOL_DEFAULT,&panelTexture,nullptr)))return false;
        textureDevice=device;
    }
    panel->Paint(active,requested,ready,false,arrows);
    const auto* pixels=static_cast<const DWORD*>(panel->pixels);
    const std::vector<DWORD> black(pixels,pixels+static_cast<size_t>(width)*height);
    panel->Paint(active,requested,ready,true,arrows);
    D3DLOCKED_RECT lock{};
    if(FAILED(panelTexture->LockRect(0,&lock,nullptr,D3DLOCK_DISCARD))){ReleaseTexture();return false;}
    if(!lock.pBits || lock.Pitch<=0 || static_cast<size_t>(lock.Pitch)/sizeof(DWORD)<static_cast<size_t>(width) ||
       static_cast<size_t>(height)>SIZE_MAX/static_cast<size_t>(lock.Pitch)){
        panelTexture->UnlockRect(0);
        ReleaseTexture();
        return false;
    }
    for(int y=0;y<height;++y){
        auto* output=reinterpret_cast<DWORD*>(static_cast<BYTE*>(lock.pBits)+static_cast<size_t>(y)*lock.Pitch);
        for(int x=0;x<width;++x){
            const auto i=static_cast<size_t>(y)*width+x;
            const int matte=static_cast<int>(pixels[i]&255)-static_cast<int>(black[i]&255);
            const auto alpha=static_cast<DWORD>(255-std::clamp(matte,0,255));
            output[x]=(alpha<<24)|(black[i]&0xffffff);
        }
    }
    if(FAILED(panelTexture->UnlockRect(0))){ReleaseTexture();return false;}
    lastSelection=selection.selected;
    lastFirst=selection.first;
    lastActive=active;
    lastRequest=requested;
    lastReady=ready;
    lastArrows=arrows;
    return true;
}

static void Draw(IDirect3DDevice9* device,IDirect3DSurface9* target,bool inScene=false){
    if(!visible.load()){ReleaseTexture();return;}
    const int active=InterlockedCompareExchange(&activeStation,0,0);
    ApplyInput(active);
    const int requested=InterlockedCompareExchange(&requestedStation,0,0);
    const bool ready=InterlockedCompareExchange(&streamReady,0,0)!=0;
    D3DSURFACE_DESC info{};
    if(FAILED(target->GetDesc(&info)))return;
    const float scale=1.5f*std::min(info.Width/1920.0f,info.Height/1080.0f);
    const int width=std::max(1,static_cast<int>(std::round(panelWidth*scale)));
    const int height=std::max(1,static_cast<int>(std::round(panelHeight*scale)));
    if(!PrepareTexture(device,width,height,active,requested,ready)){
        Record(Event::drawError);
        return;
    }

    IDirect3DStateBlock9* state=nullptr;
    if(FAILED(device->CreateStateBlock(D3DSBT_ALL,&state))){Record(Event::drawError);return;}
    bool drawn=false;
    IDirect3DSurface9* oldTarget=nullptr;
    IDirect3DSurface9* oldDepth=nullptr;
    if(SUCCEEDED(state->Capture()) && SUCCEEDED(device->GetRenderTarget(0,&oldTarget))){
        device->GetDepthStencilSurface(&oldDepth);
        device->SetDepthStencilSurface(nullptr);
        if(SUCCEEDED(device->SetRenderTarget(0,target)) && (inScene || SUCCEEDED(device->BeginScene()))){
            const D3DVIEWPORT9 viewport{0,0,info.Width,info.Height,0.0f,1.0f};
            device->SetViewport(&viewport);
            device->SetVertexShader(nullptr);
            device->SetPixelShader(nullptr);
            device->SetStreamSourceFreq(0,1);
            device->SetStreamSourceFreq(1,1);
            device->SetRenderState(D3DRS_MULTISAMPLEMASK,0xffffffff);
            device->SetFVF(D3DFVF_XYZRHW|D3DFVF_TEX1);
            device->SetRenderState(D3DRS_ZENABLE,FALSE);
            device->SetRenderState(D3DRS_STENCILENABLE,FALSE);
            device->SetRenderState(D3DRS_ALPHABLENDENABLE,TRUE);
            device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,FALSE);
            device->SetRenderState(D3DRS_BLENDOP,D3DBLENDOP_ADD);
            device->SetRenderState(D3DRS_SRCBLEND,D3DBLEND_ONE);
            device->SetRenderState(D3DRS_DESTBLEND,D3DBLEND_INVSRCALPHA);
            device->SetRenderState(D3DRS_ALPHATESTENABLE,FALSE);
            device->SetRenderState(D3DRS_CULLMODE,D3DCULL_NONE);
            device->SetRenderState(D3DRS_FILLMODE,D3DFILL_SOLID);
            device->SetRenderState(D3DRS_CLIPPLANEENABLE,0);
            device->SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE);
            device->SetRenderState(D3DRS_FOGENABLE,FALSE);
            device->SetRenderState(D3DRS_SRGBWRITEENABLE,FALSE);
            device->SetRenderState(D3DRS_COLORWRITEENABLE,0xf);
            device->SetTexture(0,panelTexture);
            device->SetTextureStageState(0,D3DTSS_COLOROP,D3DTOP_SELECTARG1);
            device->SetTextureStageState(0,D3DTSS_COLORARG1,D3DTA_TEXTURE);
            device->SetTextureStageState(0,D3DTSS_ALPHAOP,D3DTOP_SELECTARG1);
            device->SetTextureStageState(0,D3DTSS_ALPHAARG1,D3DTA_TEXTURE);
            device->SetTextureStageState(0,D3DTSS_TEXTURETRANSFORMFLAGS,D3DTTFF_DISABLE);
            device->SetTextureStageState(0,D3DTSS_TEXCOORDINDEX,0);
            device->SetTextureStageState(1,D3DTSS_COLOROP,D3DTOP_DISABLE);
            device->SetSamplerState(0,D3DSAMP_MINFILTER,D3DTEXF_POINT);
            device->SetSamplerState(0,D3DSAMP_MAGFILTER,D3DTEXF_POINT);
            device->SetSamplerState(0,D3DSAMP_MIPFILTER,D3DTEXF_NONE);
            device->SetSamplerState(0,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP);
            device->SetSamplerState(0,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP);
            device->SetSamplerState(0,D3DSAMP_SRGBTEXTURE,FALSE);

            const int margin=(width+10)/20;
            const float x=static_cast<float>(margin)-0.5f;
            const float y=x;
            struct Vertex { float x,y,z,rhw,u,v; };
            const float u=static_cast<float>(width)/textureWidth;
            const float v=static_cast<float>(height)/textureHeight;
            const Vertex quad[]={{x,y,0,1,0,0},{x+width,y,0,1,u,0},
                                 {x,y+height,0,1,0,v},{x+width,y+height,0,1,u,v}};
            drawn=SUCCEEDED(device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP,2,quad,sizeof(Vertex)));
            if(!inScene)device->EndScene();
        }
        device->SetRenderTarget(0,oldTarget);
        device->SetDepthStencilSurface(oldDepth);
        state->Apply();
    }
    if(oldDepth)oldDepth->Release();
    if(oldTarget)oldTarget->Release();
    state->Release();
    if(drawn)lastDraw.store(GetTickCount64());
    Record(drawn?Event::draw:Event::drawError);
}

using CreateFactory=IDirect3D9* (WINAPI*)(UINT);
using CreateDevice=HRESULT (WINAPI*)(IDirect3D9*,UINT,D3DDEVTYPE,HWND,DWORD,D3DPRESENT_PARAMETERS*,IDirect3DDevice9**);
using DevicePresent=HRESULT (WINAPI*)(IDirect3DDevice9*,const RECT*,const RECT*,HWND,const RGNDATA*);
using SwapPresent=HRESULT (WINAPI*)(IDirect3DSwapChain9*,const RECT*,const RECT*,HWND,const RGNDATA*,DWORD);
using Reset=HRESULT (WINAPI*)(IDirect3DDevice9*,D3DPRESENT_PARAMETERS*);
static CreateFactory createFactory=nullptr;
static CreateDevice createDevice=nullptr;
static DevicePresent devicePresent=nullptr;
struct SwapHook { void** table=nullptr; SwapPresent original=nullptr; };
static std::mutex swapHookLock;
static std::array<SwapHook,4> swapHooks{};
static std::atomic<bool> useRealSwap{false};
static Reset reset=nullptr;
static std::atomic<IDirect3DDevice9*> gameDevice{nullptr};
static std::atomic<void**> primarySwapTable{nullptr};
static std::atomic<IDirect3DDevice9*> forwardingWrapper{nullptr};
static thread_local bool insideDevicePresent=false;

// Steam Overlay can route native swap-chain Present back through the patched
// vtable. Leave both native Present slots alone.
static bool WindowsD3D9Loaded(){
    wchar_t path[MAX_PATH]{};
    const UINT n=GetSystemDirectoryW(path,MAX_PATH);
    if(n && n<MAX_PATH && !wcscat_s(path,L"\\d3d9.dll") && GetModuleHandleW(path))return true;
    const UINT wow=GetSystemWow64DirectoryW(path,MAX_PATH);
    return wow && wow<MAX_PATH && !wcscat_s(path,L"\\d3d9.dll") && GetModuleHandleW(path);
}

using EndSceneFn=HRESULT (WINAPI*)(IDirect3DDevice9*);
static EndSceneFn originalEndScene=nullptr;
static Reset nativeReset=nullptr;
static std::atomic<IDirect3DDevice9*> nativeDevice{nullptr};
using GetChainFn=HRESULT (WINAPI*)(IDirect3DDevice9*,UINT,IDirect3DSwapChain9**);
static GetChainFn originalGetChain=nullptr;
static std::atomic<ULONGLONG> lastGamePresent{0};
static thread_local bool drawingChain=false;

// Wrap only the reference returned to GTA. Steam and D3D9 keep the real chain.
class GameChain final : public IDirect3DSwapChain9 {
    IDirect3DSwapChain9* chain;
    std::atomic<ULONG> refs{1};
public:
    explicit GameChain(IDirect3DSwapChain9* real):chain(real){}
    HRESULT WINAPI QueryInterface(REFIID iid,void** out) override {
        if(!out)return E_POINTER;
        if(iid==__uuidof(IUnknown) || iid==__uuidof(IDirect3DSwapChain9)){
            *out=static_cast<IDirect3DSwapChain9*>(this);
            AddRef();
            return S_OK;
        }
        return chain->QueryInterface(iid,out);
    }
    ULONG WINAPI AddRef() override {return ++refs;}
    ULONG WINAPI Release() override {
        const ULONG count=--refs;
        if(!count){chain->Release();delete this;}
        return count;
    }
    HRESULT WINAPI Present(const RECT* src,const RECT* dst,HWND wnd,const RGNDATA* dirty,DWORD flags) override {
        lastGamePresent.store(GetTickCount64());
        {
            std::lock_guard<std::mutex> guard(graphicsLock);
            if(!visible.load())ReleaseTexture();
            else{
                IDirect3DDevice9* device=nullptr;
                IDirect3DSurface9* target=nullptr;
                if(SUCCEEDED(chain->GetDevice(&device))){
                    if(SUCCEEDED(chain->GetBackBuffer(0,D3DBACKBUFFER_TYPE_MONO,&target))){
                        drawingChain=true;
                        Draw(device,target);
                        drawingChain=false;
                        target->Release();
                    }
                    device->Release();
                }
            }
        }
        return chain->Present(src,dst,wnd,dirty,flags);
    }
    HRESULT WINAPI GetFrontBufferData(IDirect3DSurface9* s) override {return chain->GetFrontBufferData(s);}
    HRESULT WINAPI GetBackBuffer(UINT i,D3DBACKBUFFER_TYPE type,IDirect3DSurface9** out) override {
        return chain->GetBackBuffer(i,type,out);
    }
    HRESULT WINAPI GetRasterStatus(D3DRASTER_STATUS* out) override {return chain->GetRasterStatus(out);}
    HRESULT WINAPI GetDisplayMode(D3DDISPLAYMODE* out) override {return chain->GetDisplayMode(out);}
    HRESULT WINAPI GetDevice(IDirect3DDevice9** out) override {return chain->GetDevice(out);}
    HRESULT WINAPI GetPresentParameters(D3DPRESENT_PARAMETERS* out) override {return chain->GetPresentParameters(out);}
};

static HRESULT WINAPI NativeGetChain(IDirect3DDevice9* device,UINT index,IDirect3DSwapChain9** out){
    const HRESULT hr=originalGetChain(device,index,out);
    if(SUCCEEDED(hr) && !index && out && *out && device==nativeDevice.load()){
        MEMORY_BASIC_INFORMATION caller{};
        if(VirtualQuery(_ReturnAddress(),&caller,sizeof(caller)) && caller.AllocationBase==GetModuleHandleW(nullptr)){
            if(auto* proxy=new(std::nothrow) GameChain(*out))*out=proxy;
        }
    }
    return hr;
}

static HRESULT WINAPI NativeEndScene(IDirect3DDevice9* device){
    if(!drawingChain && device==nativeDevice.load()){
        if(!gameWindow.load()){
            D3DDEVICE_CREATION_PARAMETERS params{};
            if(SUCCEEDED(device->GetCreationParameters(&params)))AttachInput(params.hFocusWindow);
        }
        const auto tick=lastGamePresent.load();
        if(tick && GetTickCount64()-tick<500)return originalEndScene(device);
        std::lock_guard<std::mutex> guard(graphicsLock);
        if(!visible.load())ReleaseTexture();
        else{
            IDirect3DSurface9* surface=nullptr;
            if(SUCCEEDED(device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&surface))){
                Draw(device,surface,true);
                surface->Release();
            }
        }
    }
    return originalEndScene(device);
}

static HRESULT WINAPI NativeReset(IDirect3DDevice9* device,D3DPRESENT_PARAMETERS* params){
    if(device==nativeDevice.load()){
        std::lock_guard<std::mutex> guard(graphicsLock);
        ReleaseTexture();
    }
    return nativeReset(device,params);
}

// Called under deviceHookLock. The discovery thread never calls native COM methods.
static bool AttachNative(IDirect3DDevice9* device,void** table){
    if(!nativeReset)Patch(&table[16],reinterpret_cast<void*>(&NativeReset),reinterpret_cast<void**>(&nativeReset));
    if(table[16]!=reinterpret_cast<void*>(&NativeReset))return false;
    if(!originalEndScene)Patch(&table[42],reinterpret_cast<void*>(&NativeEndScene),reinterpret_cast<void**>(&originalEndScene));
    if(table[42]!=reinterpret_cast<void*>(&NativeEndScene))return false;
    if(!originalGetChain)Patch(&table[14],reinterpret_cast<void*>(&NativeGetChain),reinterpret_cast<void**>(&originalGetChain));
    nativeDevice.store(device);
    return true;
}

static HRESULT WINAPI PresentSwap(IDirect3DSwapChain9* chain,const RECT* src,const RECT* dst,
                                   HWND hwnd,const RGNDATA* dirty,DWORD flags){
    Record(Event::swapCallback);
    const auto table=*reinterpret_cast<void***>(chain);
    if(!insideDevicePresent && table==primarySwapTable.load()){
        Record(Event::present);
        std::lock_guard<std::mutex> guard(graphicsLock);
        if(visible.load() || panelTexture){
            IDirect3DDevice9* device=nullptr;
            if(SUCCEEDED(chain->GetDevice(&device))){
                IDirect3DSurface9* surface=nullptr;
                if(SUCCEEDED(chain->GetBackBuffer(0,D3DBACKBUFFER_TYPE_MONO,&surface))){
                    Draw(device,surface);
                    surface->Release();
                }else Record(Event::drawError);
                device->Release();
            }
        }
    }
    SwapPresent original=nullptr;
    {
        std::lock_guard<std::mutex> guard(swapHookLock);
        for(const auto& hook:swapHooks)if(hook.table==table){original=hook.original;break;}
    }
    return original?original(chain,src,dst,hwnd,dirty,flags):D3DERR_INVALIDCALL;
}

static bool HookSwapChain(IDirect3DDevice9* device){
    IDirect3DSwapChain9* chain=nullptr;
    if(FAILED(device->GetSwapChain(0,&chain)) || !chain)return false;
    auto table=*reinterpret_cast<void***>(chain);
    bool hooked=false;
    {
        std::lock_guard<std::mutex> guard(swapHookLock);
        for(auto& hook:swapHooks){
            if(hook.table==table){hooked=true;break;}
            if(hook.table)continue;
            if(Patch(&table[3],reinterpret_cast<void*>(&PresentSwap),reinterpret_cast<void**>(&hook.original))){
                hook.table=table;
                hooked=true;
                Record(Event::swapHook);
            }
            break;
        }
    }
    if(hooked)primarySwapTable.store(table);
    chain->Release();
    return hooked;
}

static bool IsExecutableAddress(uintptr_t address);

static IDirect3DDevice9* FindForwardedDevice(IDirect3DDevice9* wrapper,void**& verifiedTable){
    // This field belongs to the Steam 1.2.0.59 game's forwarding device,
    // not to arbitrary D3D9 implementations returned by the factory.
    if(wrapper!=forwardingWrapper.load())return nullptr;
    const auto address=reinterpret_cast<uintptr_t>(wrapper);
    uintptr_t instance=0,table=0;
    uintptr_t methods[43]{};
    MEMORY_BASIC_INFORMATION memory{};
    if(!ReadGameState(address+0x11AC,instance) || instance==address ||
       !ReadGameState(instance,table) || table%alignof(void*) ||
       !VirtualQuery(reinterpret_cast<void*>(table),&memory,sizeof(memory)) ||
       memory.State!=MEM_COMMIT ||
       (memory.Type!=MEM_IMAGE && !(memory.Type==MEM_PRIVATE && memory.Protect==PAGE_READWRITE)) ||
       memory.RegionSize-(table-reinterpret_cast<uintptr_t>(memory.BaseAddress))<sizeof(methods) ||
       !ReadGameState(table,methods) ||
       !IsExecutableAddress(methods[9]) || !IsExecutableAddress(methods[14]) ||
       !IsExecutableAddress(methods[16]) || !IsExecutableAddress(methods[17]) ||
       !IsExecutableAddress(methods[42]))return nullptr;
    // Native D3D9 can allocate a private per-device table. Recheck both
    // links after validating the methods, without calling the device.
    uintptr_t current=0;
    if(!ReadGameState(address+0x11AC,current) || current!=instance ||
       !ReadGameState(instance,current) || current!=table)return nullptr;
    verifiedTable=reinterpret_cast<void**>(table);
    return reinterpret_cast<IDirect3DDevice9*>(instance);
}

static HRESULT WINAPI PresentDevice(IDirect3DDevice9* device,const RECT* src,const RECT* dst,
                                     HWND hwnd,const RGNDATA* dirty){
    Record(Event::deviceCallback);
    const bool drawHere=!insideDevicePresent && device==gameDevice.load() && !useRealSwap.load();
    if(drawHere){
        Record(Event::present);
        std::lock_guard<std::mutex> guard(graphicsLock);
        if(visible.load() || panelTexture){
            IDirect3DSurface9* surface=nullptr;
            if(SUCCEEDED(device->GetBackBuffer(0,0,D3DBACKBUFFER_TYPE_MONO,&surface))){
                Draw(device,surface);
                surface->Release();
            }else Record(Event::drawError);
        }
    }
    const bool alreadyInside=insideDevicePresent;
    insideDevicePresent=alreadyInside || drawHere;
    const HRESULT result=devicePresent(device,src,dst,hwnd,dirty);
    insideDevicePresent=alreadyInside;
    return result;
}

static HRESULT WINAPI ResetDevice(IDirect3DDevice9* device,D3DPRESENT_PARAMETERS* params){
    if(device==gameDevice.load() && !useRealSwap.load()){
        primarySwapTable.store(nullptr);
        std::lock_guard<std::mutex> guard(graphicsLock);
        ReleaseTexture();
    }
    const HRESULT result=reset(device,params);
    if(SUCCEEDED(result) && device==gameDevice.load() && !useRealSwap.load())HookSwapChain(device);
    return result;
}

static std::mutex deviceHookLock;
static void AttachDevice(IDirect3DDevice9* device,HWND focus){
    std::lock_guard<std::mutex> guard(deviceHookLock);
    if(useRealSwap.load())return; // Keep the game wrapper once its real chain is found.
    if(gameDevice.load()==device)return;
    auto table=*reinterpret_cast<void***>(device);
    if(WindowsD3D9Loaded()){
        if(AttachNative(device,table))AttachInput(focus);
        return;
    }
    if(!reset)Patch(&table[16],reinterpret_cast<void*>(&ResetDevice),reinterpret_cast<void**>(&reset));
    // Install Reset before allowing any default-pool texture to be created.
    if(table[16]!=reinterpret_cast<void*>(&ResetDevice))return;
    if(!devicePresent)Patch(&table[17],reinterpret_cast<void*>(&PresentDevice),reinterpret_cast<void**>(&devicePresent));
    if(table[17]!=reinterpret_cast<void*>(&PresentDevice))return;
    gameDevice.store(device);
    HookSwapChain(device);
    AttachInput(focus);
    Record(Event::deviceHook);
}

static HRESULT WINAPI MakeDevice(IDirect3D9* factory,UINT adapter,D3DDEVTYPE type,HWND focus,
                                   DWORD behavior,D3DPRESENT_PARAMETERS* params,IDirect3DDevice9** result){
    const HRESULT hr=createDevice(factory,adapter,type,focus,behavior,params,result);
    if(SUCCEEDED(hr) && result && *result)
        AttachDevice(*result,focus?focus:params?params->hDeviceWindow:nullptr);
    return hr;
}

static IDirect3D9* WINAPI MakeFactory(UINT sdk){
    Record(Event::factory);
    auto* factory=createFactory(sdk);
    static std::mutex factoryLock;
    std::lock_guard<std::mutex> guard(factoryLock);
    if(factory && !createDevice){
        auto table=*reinterpret_cast<void***>(factory);
        Patch(&table[16],reinterpret_cast<void*>(&MakeDevice),reinterpret_cast<void**>(&createDevice));
    }
    return factory;
}

static bool IsExecutableAddress(uintptr_t address){
    MEMORY_BASIC_INFORMATION memory{};
    if(!address || !VirtualQuery(reinterpret_cast<const void*>(address),&memory,sizeof(memory)) ||
       memory.State!=MEM_COMMIT || (memory.Protect&PAGE_GUARD))return false;
    return (memory.Protect&(PAGE_EXECUTE|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY))!=0;
}

static uintptr_t ExistingDeviceSlot(uintptr_t base){
    if(!base)return 0;
    // Steam 1.2.0.59 graphics initialization compares the device global with zero.
    constexpr uintptr_t site=0x20B25;
    BYTE instruction[12]{};
    if(!ReadGameState(base+site,instruction) || instruction[0]!=0x83 || instruction[1]!=0x3D ||
       instruction[6]!=0 || instruction[7]!=0x74)return 0;
    uintptr_t slot=0;
    memcpy(&slot,instruction+2,sizeof(slot));
    // Only accept an aligned address in writable data belonging to the game image.
    MEMORY_BASIC_INFORMATION memory{};
    if(slot%alignof(uintptr_t) ||
       !VirtualQuery(reinterpret_cast<const void*>(slot),&memory,sizeof(memory)) ||
       reinterpret_cast<uintptr_t>(memory.AllocationBase)!=base || memory.State!=MEM_COMMIT ||
       (memory.Protect&0xff)!=PAGE_READWRITE)return 0;
    return slot;
}

static Reset resetForwarded=nullptr;
static EndSceneFn forwardedEndScene=nullptr;
static std::atomic<IDirect3DDevice9*> forwardedTarget{nullptr};

// The probe only identifies the device. Acquire the swap chain while the
// renderer holds a live device reference, never through a borrowed pointer.
static HRESULT WINAPI ForwardedEndScene(IDirect3DDevice9* device){
    if(device==forwardedTarget.load() && !useRealSwap.load() && HookSwapChain(device)){
        useRealSwap.store(true);
        D3DDEVICE_CREATION_PARAMETERS params{};
        if(SUCCEEDED(device->GetCreationParameters(&params)))AttachInput(params.hFocusWindow);
    }
    return forwardedEndScene(device);
}

static HRESULT WINAPI ResetForwarded(IDirect3DDevice9* device,D3DPRESENT_PARAMETERS* params){
    if(device!=forwardedTarget.load())return resetForwarded(device,params);
    primarySwapTable.store(nullptr);
    {
        std::lock_guard<std::mutex> guard(graphicsLock);
        ReleaseTexture();
    }
    const HRESULT result=resetForwarded(device,params);
    if(SUCCEEDED(result))HookSwapChain(device);
    return result;
}

static DWORD WINAPI FindExistingDevice(void* module){
    const auto game=static_cast<HMODULE>(module);
    const auto base=reinterpret_cast<uintptr_t>(game);
    uintptr_t slot=0;
    for(int attempt=0;attempt<450 && !useRealSwap.load();++attempt){
        if(!slot && FindPauseQuery(game)){
            slot=ExistingDeviceSlot(base);
            if(slot)Record(Event::deviceSlot);
        }
        uintptr_t instance=0;
        // The global must point to the verified in-image wrapper before we inspect its fields.
        if(slot && ReadGameState(slot,instance) && instance==base+0x14DC2B8){
            auto* wrapper=reinterpret_cast<IDirect3DDevice9*>(instance);
            if(forwardingWrapper.exchange(wrapper)!=wrapper)Record(Event::wrapperFound);
            const bool native=WindowsD3D9Loaded();
            std::lock_guard<std::mutex> guard(deviceHookLock);
            void** table=nullptr;
            if(auto* forwarded=FindForwardedDevice(wrapper,table)){
                Record(Event::realDevice);
                if(native){
                    if(AttachNative(forwarded,table))return 0;
                }else{
                    if(!resetForwarded)
                        Patch(&table[16],reinterpret_cast<void*>(&ResetForwarded),reinterpret_cast<void**>(&resetForwarded));
                    if(table[16]==reinterpret_cast<void*>(&ResetForwarded)){
                        if(!forwardedEndScene)
                            Patch(&table[42],reinterpret_cast<void*>(&ForwardedEndScene),reinterpret_cast<void**>(&forwardedEndScene));
                        if(table[42]==reinterpret_cast<void*>(&ForwardedEndScene))forwardedTarget.store(forwarded);
                    }
                }
            }
        }
        Sleep(100);
    }
    return 0;
}

static void Install(HMODULE game){
    InitializeTelemetry();
    Record(Event::loaded);
    labels.reserve(stations.size());
    for(const auto& station:stations)labels.push_back(Utf8ToWide(station.name));
    if(HookGameImport(game,"d3d9.dll","Direct3DCreate9",
                      reinterpret_cast<void*>(&MakeFactory),reinterpret_cast<void**>(&createFactory)))Record(Event::importHook);
    HANDLE probe=CreateThread(nullptr,0,FindExistingDevice,game,0,nullptr);
    if(probe)CloseHandle(probe);
}

} // namespace radio_menu

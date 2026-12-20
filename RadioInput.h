#pragma once

// Included by RadioMenu.h inside radio_menu, after the menu input queue.
namespace direct_input {

using Device=IDirectInputDevice8A;
using InputApi=IDirectInput8A;
using CreateApi=HRESULT (WINAPI*)(HINSTANCE,DWORD,REFIID,LPVOID*,LPUNKNOWN);
using CreateDevice=HRESULT (WINAPI*)(InputApi*,REFGUID,Device**,LPUNKNOWN);
using GetState=HRESULT (WINAPI*)(Device*,DWORD,LPVOID);
using GetData=HRESULT (WINAPI*)(Device*,DWORD,LPDIDEVICEOBJECTDATA,LPDWORD,DWORD);
using SetFormat=HRESULT (WINAPI*)(Device*,LPCDIDATAFORMAT);

static CreateApi createApi=nullptr;
static CreateDevice createDevice=nullptr;
static std::mutex deviceLock;

struct DeviceHooks {
    void** table=nullptr;
    GetState state=nullptr;
    GetData data=nullptr;
    SetFormat format=nullptr;
};
struct DeviceInfo {
    Device* device=nullptr;
    bool mouse=false;
    DWORD wheelOffset=0;
    bool hasWheel=false;
};

static std::array<DeviceHooks,8> hookTables{};
static std::vector<DeviceInfo> devices;

static DeviceHooks FindHooks(Device* device,DeviceInfo& info){
    const auto table=*reinterpret_cast<void***>(device);
    std::lock_guard<std::mutex> guard(deviceLock);
    for(const auto& item:devices){
        if(item.device==device){info=item;break;}
    }
    for(const auto& hooks:hookTables){
        if(hooks.table==table)return hooks;
    }
    return {};
}

static bool Recent(ULONGLONG stamp,ULONGLONG now,DWORD milliseconds){
    return stamp && now-stamp<milliseconds;
}

static HRESULT WINAPI ReadState(Device* device,DWORD size,LPVOID buffer){
    DeviceInfo info;
    const auto hooks=FindHooks(device,info);
    const HRESULT hr=hooks.state(device,size,buffer);
    if(FAILED(hr) || !buffer || !info.device)return hr;

    const auto now=GetTickCount64();
    const bool open=CapturingInput();
    if(info.mouse && info.hasWheel){
        lastDirectWheel.store(now);
        lastMouseState.store(now);
        if(open && info.wheelOffset<=size && size-info.wheelOffset>=sizeof(LONG)){
            LONG delta=0;
            memcpy(&delta,static_cast<BYTE*>(buffer)+info.wheelOffset,sizeof(delta));
            ScrollWheel(delta);
        }
    }
    if(open && !info.mouse && size>DIK_ESCAPE &&
       (static_cast<const BYTE*>(buffer)[DIK_ESCAPE]&0x80))CloseOnEscape();
    if(open || now<inputReleaseUntil.load()){
        if(open)Record(info.mouse?Event::mouseCaptured:Event::keyboardCaptured);
        memset(buffer,0,size);
    }else if(!info.mouse && escapeOwned.load() && size>DIK_ESCAPE){
        static_cast<BYTE*>(buffer)[DIK_ESCAPE]=0;
    }
    return hr;
}

static HRESULT WINAPI ReadData(Device* device,DWORD stride,LPDIDEVICEOBJECTDATA buffer,
                               LPDWORD count,DWORD flags){
    DeviceInfo info;
    const auto hooks=FindHooks(device,info);
    const HRESULT hr=hooks.data(device,stride,buffer,count,flags);
    if(FAILED(hr) || !count || !info.device)return hr;

    const auto now=GetTickCount64();
    const bool open=CapturingInput();
    if(info.mouse && info.hasWheel)lastDirectWheel.store(now);
    if(stride<2*sizeof(DWORD)){
        if(open || now<inputReleaseUntil.load())*count=0;
        return hr;
    }
    auto* data=reinterpret_cast<BYTE*>(buffer);
    if(open || now<inputReleaseUntil.load()){
        if(open)Record(info.mouse?Event::mouseCaptured:Event::keyboardCaptured);
        if(open && data && !(flags&DIGDD_PEEK)){
            const bool readWheel=info.mouse && info.hasWheel && !Recent(lastMouseState.load(),now,200);
            if(readWheel || !info.mouse){
                for(DWORD i=0;i<*count;++i){
                    DWORD offset=0,dataValue=0;
                    memcpy(&offset,data+i*static_cast<size_t>(stride),sizeof(offset));
                    memcpy(&dataValue,data+i*static_cast<size_t>(stride)+sizeof(offset),sizeof(dataValue));
                    if(readWheel && offset==info.wheelOffset)ScrollWheel(static_cast<LONG>(dataValue));
                    if(!info.mouse && offset==DIK_ESCAPE && (dataValue&0x80))CloseOnEscape();
                }
            }
        }
        *count=0;
    }else if(data && !info.mouse && escapeOwned.load()){
        DWORD written=0;
        for(DWORD i=0;i<*count;++i){
            auto* event=data+i*static_cast<size_t>(stride);
            DWORD offset=0;
            memcpy(&offset,event,sizeof(offset));
            if(offset==DIK_ESCAPE)continue;
            if(written!=i)memmove(data+written*static_cast<size_t>(stride),event,stride);
            ++written;
        }
        *count=written;
    }
    return hr;
}

static HRESULT WINAPI SetDataFormat(Device* device,LPCDIDATAFORMAT format){
    DeviceInfo info;
    const auto hooks=FindHooks(device,info);
    const HRESULT hr=hooks.format(device,format);
    if(FAILED(hr) || !info.mouse || !format)return hr;
    info.hasWheel=false;
    if(format->rgodf && format->dwObjSize>=sizeof(DIOBJECTDATAFORMAT)){
        const auto* objects=reinterpret_cast<const BYTE*>(format->rgodf);
        for(DWORD i=0;i<format->dwNumObjs;++i){
            const auto* item=reinterpret_cast<const DIOBJECTDATAFORMAT*>(objects+i*static_cast<size_t>(format->dwObjSize));
            if(item->pguid && IsEqualGUID(*item->pguid,GUID_ZAxis)){
                info.wheelOffset=item->dwOfs;
                info.hasWheel=true;
                break;
            }
        }
    }
    std::lock_guard<std::mutex> guard(deviceLock);
    for(auto& item:devices)if(item.device==device){item=info;break;}
    return hr;
}

static void AttachDevice(Device* device,bool mouse){
    auto table=*reinterpret_cast<void***>(device);
    std::lock_guard<std::mutex> guard(deviceLock);
    for(auto& hooks:hookTables){
        if(hooks.table && hooks.table!=table)continue;
        if(!hooks.table){
            hooks.table=table;
            Patch(&table[9],reinterpret_cast<void*>(&ReadState),reinterpret_cast<void**>(&hooks.state));
            Patch(&table[10],reinterpret_cast<void*>(&ReadData),reinterpret_cast<void**>(&hooks.data));
            Patch(&table[11],reinterpret_cast<void*>(&SetDataFormat),reinterpret_cast<void**>(&hooks.format));
        }
        const DeviceInfo info{device,mouse,DIMOFS_Z,mouse};
        for(auto& item:devices){
            if(item.device==device){item=info;return;}
        }
        devices.push_back(info);
        Record(mouse?Event::mouseDevice:Event::keyboardDevice);
        return;
    }
}

static HRESULT WINAPI MakeDevice(InputApi* self,REFGUID type,Device** device,LPUNKNOWN outer){
    const HRESULT hr=createDevice(self,type,device,outer);
    if(SUCCEEDED(hr) && device && *device){
        const bool mouse=IsEqualGUID(type,GUID_SysMouse);
        if(mouse || IsEqualGUID(type,GUID_SysKeyboard))AttachDevice(*device,mouse);
    }
    return hr;
}

static HRESULT WINAPI MakeApi(HINSTANCE instance,DWORD version,REFIID iid,LPVOID* api,LPUNKNOWN outer){
    const HRESULT hr=createApi(instance,version,iid,api,outer);
    if(SUCCEEDED(hr) && api && *api && !createDevice &&
       (IsEqualGUID(iid,IID_IDirectInput8A) || IsEqualGUID(iid,IID_IDirectInput8W))){
        auto table=*reinterpret_cast<void***>(*api);
        Patch(&table[3],reinterpret_cast<void*>(&MakeDevice),reinterpret_cast<void**>(&createDevice));
    }
    return hr;
}

static void Install(HMODULE game){
    if(HookGameImport(game,"DINPUT8.dll","DirectInput8Create",
                      reinterpret_cast<void*>(&MakeApi),reinterpret_cast<void**>(&createApi)))Record(Event::inputImport);
}

} // namespace direct_input

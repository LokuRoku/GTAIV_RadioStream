#pragma once

#include <winhttp.h>
#include <shlwapi.h>
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shlwapi.lib")

namespace twitch {

struct InternetHandle {
    HINTERNET value;
    ~InternetHandle(){if(value)WinHttpCloseHandle(value);}
};

using Cancelled = bool (*)(LONG);

static bool Request(HINTERNET session,const wchar_t* host,const wchar_t* path,
                    const wchar_t* headers,const std::string& payload,
                    LONG station,Cancelled cancelled,std::string& result){
    if(cancelled(station))return false;
    InternetHandle connection{WinHttpConnect(session,host,INTERNET_DEFAULT_HTTPS_PORT,0)};
    if(!connection.value)return false;
    InternetHandle request{WinHttpOpenRequest(connection.value,payload.empty()?L"GET":L"POST",
        path,nullptr,WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE|WINHTTP_FLAG_ESCAPE_DISABLE_QUERY)};
    if(!request.value)return false;
    DWORD options=WINHTTP_DISABLE_COOKIES|WINHTTP_DISABLE_REDIRECTS;
    if(!WinHttpSetOption(request.value,WINHTTP_OPTION_DISABLE_FEATURE,&options,sizeof(options)))return false;
    const auto size=static_cast<DWORD>(payload.size());
    if(!WinHttpSendRequest(request.value,headers,headers?DWORD(-1):0,
                           size?const_cast<char*>(payload.data()):nullptr,size,size,0) ||
       cancelled(station) || !WinHttpReceiveResponse(request.value,nullptr))return false;

    DWORD status=0,sizeStatus=sizeof(status);
    if(!WinHttpQueryHeaders(request.value,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,&status,&sizeStatus,WINHTTP_NO_HEADER_INDEX) ||
       status!=200)return false;

    const auto deadline=GetTickCount64()+6000;
    result.clear();
    for(;;){
        if(cancelled(station) || GetTickCount64()>=deadline)return false;
        char chunk[4096];
        DWORD read=0;
        if(!WinHttpReadData(request.value,chunk,sizeof(chunk),&read))return false;
        if(!read)return !result.empty();
        if(result.size()+read>256*1024)return false;
        result.append(chunk,read);
    }
}

static std::string PercentEncode(std::string_view value){
    constexpr char hex[]="0123456789ABCDEF";
    std::string encoded;
    for(unsigned char c:value){
        if((c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') ||
           c=='-' || c=='.' || c=='_' || c=='~'){
            encoded+=static_cast<char>(c);
        }else{
            encoded+='%';
            encoded+=hex[c>>4];
            encoded+=hex[c&15];
        }
    }
    return encoded;
}

static std::string DecodeJsonString(std::string_view value){
    std::string decoded;
    for(size_t i=0;i<value.size();++i){
        char ch=value[i];
        if(ch!='\\'){decoded+=ch;continue;}
        if(++i==value.size())return {};
        switch(value[i]){
        case '"':case '\\':case '/': decoded+=value[i]; break;
        case 'b':decoded+='\b';break;
        case 'f':decoded+='\f';break;
        case 'r':decoded+='\r';break;
        case 'n':decoded+='\n';break;
        case 't':decoded+='\t';break;
        case 'u':{
            if(value.size()-i<5)return {};
            unsigned number=0;
            for(int j=0;j<4;++j){
                const char digit=value[++i];
                if(digit>='0' && digit<='9')number=(number<<4)|(digit-'0');
                else if(digit>='a' && digit<='f')number=(number<<4)|(digit-'a'+10);
                else if(digit>='A' && digit<='F')number=(number<<4)|(digit-'A'+10);
                else return {};
            }
            const auto code=static_cast<wchar_t>(number);
            char utf8[4]{};
            const int count=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,&code,1,utf8,sizeof(utf8),nullptr,nullptr);
            if(!count)return {};
            decoded.append(utf8,count);
            break;
        }
        default: return {};
        }
    }
    return decoded;
}

static std::string JsonStringField(std::string_view object,std::string_view key){
    size_t position=object.find(key);
    if(position==std::string_view::npos)return {};
    position=object.find_first_not_of(" \t\r\n",position+key.size());
    if(position==std::string_view::npos || object[position]!=':')return {};
    position=object.find_first_not_of(" \t\r\n",position+1);
    if(position==std::string_view::npos || object[position]!='"')return {};
    const size_t start=++position;
    for(;position<object.size();++position){
        if(object[position]=='\\'){++position;continue;}
        if(object[position]=='"')return DecodeJsonString(object.substr(start,position-start));
    }
    return {};
}

static std::string PickPlaylist(std::string_view playlist,const std::string& masterUrl){
    if(playlist.substr(0,3)=="\xef\xbb\xbf")playlist.remove_prefix(3);
    if(playlist.substr(0,7)!="#EXTM3U")return {};
    std::string firstVariant;
    std::vector<char> combined(16384);
    bool variant=false, audioGroup=false;
    while(!playlist.empty()){
        const auto end=playlist.find('\n');
        auto line=playlist.substr(0,end);
        playlist.remove_prefix(end==std::string_view::npos?playlist.size():end+1);
        if(!line.empty() && line.back()=='\r')line.remove_suffix(1);
        if(line.substr(0,18)=="#EXT-X-STREAM-INF:"){
            variant=true;
            const auto codecs=line.find("CODECS=\"mp4a");
            const auto endCodecs=codecs==std::string_view::npos?codecs:line.find('"',codecs+8);
            audioGroup=line.find("AUDIO=\"audio_only\"")!=std::string_view::npos ||
                       (endCodecs!=std::string_view::npos &&
                        line.find(',',codecs)>endCodecs &&
                        line.find("RESOLUTION=")==std::string_view::npos);
        }else if(!line.empty() && line.front()!='#' && variant){
            variant=false;
            if(std::any_of(line.begin(),line.end(),[](unsigned char ch){
                return ch<=' ' || ch=='"' || ch=='\\' || ch==127;
            }))continue;
            std::string entry(line);
            DWORD length=static_cast<DWORD>(combined.size());
            if(FAILED(UrlCombineA(masterUrl.c_str(),entry.c_str(),combined.data(),&length,URL_DONT_ESCAPE_EXTRA_INFO)) ||
               length>=combined.size() || std::string_view(combined.data(),length).substr(0,8)!="https://")continue;
            if(audioGroup || line.find("/audio_only/")!=std::string_view::npos)return {combined.data(),length};
            if(firstVariant.empty())firstVariant.assign(combined.data(),length);
        }
    }
    return firstVariant;
}

static std::string Resolve(const std::string& channel,LONG station,Cancelled cancelled){
    InternetHandle session{WinHttpOpen(L"RadioStream/1.0",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0)};
    if(!session.value || !WinHttpSetTimeouts(session.value,3000,3500,3500,3500))return {};

    // Public playback request used by Twitch web clients. Keep the optional yt-dlp
    // path available if Twitch changes the web endpoint or response format.
    const std::string body=R"({"query":"{ streamPlaybackAccessToken(channelName: \")"+channel+
        R"(\" params: {platform: \"web\", playerBackend: \"mediaplayer\", playerType: \"site\"}) { value signature } }"})";
    constexpr wchar_t headers[]=L"Content-Type: text/plain;charset=UTF-8\r\n"
                                 L"Client-ID: ue6666qo983tsx6so1t0vnawi233wa\r\n";
    std::string response;
    if(!Request(session.value,L"gql.twitch.tv",L"/gql",headers,body,station,cancelled,response))return {};
    constexpr std::string_view key="\"streamPlaybackAccessToken\"";
    const auto member=response.find(key);
    if(member==std::string::npos)return {};
    const auto colon=response.find_first_not_of(" \t\r\n",member+key.size());
    if(colon==std::string::npos || response[colon]!=':')return {};
    const auto start=response.find_first_not_of(" \t\r\n",colon+1);
    if(start==std::string::npos || response[start]!='{')return {};
    const auto object=std::string_view(response).substr(start);
    const auto token=JsonStringField(object,"\"value\"");
    const auto signature=JsonStringField(object,"\"signature\"");
    if(token.empty() || signature.empty() ||
       signature.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos)return {};
    const std::string path="/api/channel/hls/"+channel+".m3u8?allow_source=true&allow_audio_only=true"
        "&allow_spectre=true&platform=web&player=twitchweb&supported_codecs=h264&p="+
        std::to_string(GetTickCount64()%9000000+1000000)+"&sig="+signature+"&token="+PercentEncode(token);
    const std::wstring widePath(path.begin(),path.end());
    if(!Request(session.value,L"usher.ttvnw.net",widePath.c_str(),nullptr,{},station,cancelled,response))return {};
    return PickPlaylist(response,"https://usher.ttvnw.net"+path);
}

} // namespace twitch

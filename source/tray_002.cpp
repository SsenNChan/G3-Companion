#include "localization.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <dbt.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <memory>
#include <vector>
#include "history.h"
#include "startup.h"
#include "alpha_device.h"
#include "manager_handoff.h"
#include "monitor_settings.h"
#include "tray_flyout.h"


constexpr UINT TrayMessage=WM_APP+1, ResultMessage=WM_APP+2, ShowMessage=WM_APP+3, ManagerExitMessage=WM_APP+4;
constexpr UINT RefreshTimer=1, DeviceTimer=2;
constexpr int RefreshId=101, ExitId=102, ManagerId=106;
constexpr UINT TrayIconId=1;
constexpr DWORD Period=600000;
constexpr wchar_t DisplayName[]=L"G3 Companion";
HWND window; HANDLE mutexHandle, stopEvent, worker;
HANDLE deviceOwnerMutex=nullptr,managerProcess=nullptr,managerWait=nullptr;
DWORD managerPid=0;
bool deviceOwned=false,managerPaused=false;
HDEVNOTIFY deviceNotice; HICON trayIcon; UINT taskbarCreated, dpi=96;
std::wstring executable, directory, settingsPath, startupPath;
bool closing=false, dark=false, trayAdded=false, notificationsOk=true;
bool lowBatteryNotifications=true;
constexpr int threshold=TrayFlyout::LowBatteryThreshold;
using Availability=MouseState::Mode;
using Result=Device::Result;
using TrayFlyout::Level;
Result status;
NativeHandle flyoutProcess;
HWND flyoutWindow=nullptr;
RECT flyoutAnchor{};
DWORD flyoutPid=0;
bool flyoutRequested=false,flyoutClosing=false;
int DisplayPercent(){return MouseState::RelativePercent(status.rawPercent);}
struct Rule { ULONGLONG start=0; bool sent=false; } firstRule, secondRule;
ULONGLONG lastSuccess=0;

Level CurrentLevel(){return TrayFlyout::BatteryLevel(status.state,managerPaused,DisplayPercent());}
LONGLONG EpochSeconds() { FILETIME f; GetSystemTimeAsFileTime(&f); ULARGE_INTEGER n; n.LowPart=f.dwLowDateTime;n.HighPart=f.dwHighDateTime;return n.QuadPart/10000000; }
bool Put(const wchar_t* key, const std::wstring& value) { return WritePrivateProfileStringW(L"Settings",key,value.c_str(),settingsPath.c_str())!=FALSE; }
std::wstring Get(const wchar_t* key) { wchar_t b[512]{};GetPrivateProfileStringW(L"Settings",key,L"",b,512,settingsPath.c_str());return b; }
void Save() {
    Put(L"FirstSent",firstRule.sent?L"1":L"0");
    Put(L"SecondSent",secondRule.sent?L"1":L"0");
}
void Load() {
    lowBatteryNotifications=GetPrivateProfileIntW(L"Monitoring",L"LowBatteryNotificationsEnabled",1,settingsPath.c_str())==1;
    wchar_t name[MAX_COMPUTERNAME_LENGTH+1]{};DWORD size=ARRAYSIZE(name);GetComputerNameW(name,&size);
    TOKEN_STATISTICS stats{};DWORD length=0;HANDLE token=nullptr;
    if(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token)){GetTokenInformation(token,TokenStatistics,&stats,sizeof(stats),&length);CloseHandle(token);}
    std::wstring scope=std::wstring(name)+L":"+std::to_wstring(stats.AuthenticationId.HighPart)+L":"+std::to_wstring(stats.AuthenticationId.LowPart);
    LONGLONG boot=EpochSeconds()-GetTickCount64()/1000, previous=_wtoi64(Get(L"BootTime").c_str());
    bool same=Get(L"Scope")==scope&&std::abs(boot-previous)<120;
    firstRule.sent=same&&Get(L"FirstSent")==L"1";secondRule.sent=same&&Get(L"SecondSent")==L"1";
    if(Put(L"Scope",scope))Put(L"BootTime",std::to_wstring(boot));Save();
}

bool Notify(bool urgent,int percent,bool test=false) {
    NOTIFYICONDATAW data{sizeof(data)};data.hWnd=window;data.uID=TrayIconId;data.uFlags=NIF_INFO;
    data.dwInfoFlags=NIIF_WARNING|NIIF_RESPECT_QUIET_TIME;
    std::wstring title=test?Localization::Get(Localization::T261):urgent?Localization::Get(Localization::T262):Localization::Get(Localization::T263);
    std::wstring text=test?Localization::Get(Localization::T264):Localization::Format(Localization::T265,{{L"percent",std::to_wstring(percent)}});
    wcsncpy_s(data.szInfoTitle,title.c_str(),_TRUNCATE);wcsncpy_s(data.szInfo,text.c_str(),_TRUNCATE);
    notificationsOk=Shell_NotifyIconW(NIM_MODIFY,&data)!=FALSE;
    return notificationsOk;
}

void Refresh(){if(!closing&&!managerPaused&&worker)SetEvent(Device::refresh);}
void PublishFlyoutStatus();
void InvalidateConnection(){Device::generation.fetch_add(1);status.state=Availability::Unknown;PublishFlyoutStatus();}
void ResetPending(){firstRule.start=secondRule.start=0;lastSuccess=0;}
void Evaluate(int percent) {
    if(!lowBatteryNotifications){ResetPending();return;}
    ULONGLONG now=GetTickCount64();
    if(lastSuccess&&now-lastSuccess>Period+60000)firstRule.start=secondRule.start=0;
    lastSuccess=now;
    if(percent>=threshold+10){bool changed=firstRule.sent||secondRule.sent;firstRule={};secondRule={};if(changed)Save();}
    auto advance=[&](Rule& rule,int limit){if(percent>limit)rule.start=0;else if(!rule.sent&&!rule.start)rule.start=now;};
    advance(firstRule,threshold);advance(secondRule,10);
    bool urgent=!secondRule.sent&&secondRule.start&&now-secondRule.start>=600000;
    bool initial=!firstRule.sent&&firstRule.start&&now-firstRule.start>=3600000;
    if(urgent){if(Notify(true,percent)){secondRule.sent=true;firstRule.sent=true;Save();}}
    else if(initial&&percent>10){if(Notify(false,percent)){firstRule.sent=true;Save();}}
}

bool IsDark(){DWORD value=1,size=sizeof(value);RegGetValueW(HKEY_CURRENT_USER,L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",L"AppsUseLightTheme",RRF_RT_REG_DWORD,nullptr,&value,&size);return value==0;}
bool InsideRoundedRect(float x,float y,float left,float top,float right,float bottom,float radius){
    const float dx=x-std::clamp(x,left+radius,right-radius);
    const float dy=y-std::clamp(y,top+radius,bottom-radius);
    return dx*dx+dy*dy<=radius*radius;
}
HICON MakeIcon(int percent,Level level,int size){
    const bool valid=level!=Level::Unknown;
    const DWORD color=!valid?0x999999:level==Level::Critical?0xe45c5c:level==Level::Low?0xd89524:dark?0xeeeeee:0x303030;
    const float fillRight=2+15*std::clamp(percent,0,100)/100.0f;
    const float fillRadius=std::min(1.0f,(fillRight-2)/2);
    // Fluent Battery regular (20px), with a transparent gap around the fill.
    // https://github.com/microsoft/fluentui-system-icons/tree/main/assets/Battery%200
    auto covered=[&](float x,float y){
        const bool outline=InsideRoundedRect(x,y,0,5,19,15,3)||InsideRoundedRect(x,y,18,8,20,12,1);
        if(outline&&!InsideRoundedRect(x,y,1,6,18,14,2))return true;
        if(valid)return fillRadius>0&&InsideRoundedRect(x,y,2,7,fillRight,13,fillRadius);
        const float position=std::clamp(((x-3)*13-(y-12.5f)*5)/194,0.0f,1.0f);
        const float dx=x-3-position*13,dy=y-12.5f+position*5;
        return dx*dx+dy*dy<=0.49f;
    };
    BITMAPINFO info{};
    info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=size;info.bmiHeader.biHeight=-size;
    info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
    DWORD* pixels=nullptr;
    HBITMAP bitmap=CreateDIBSection(nullptr,&info,DIB_RGB_COLORS,reinterpret_cast<void**>(&pixels),nullptr,0);
    if(!bitmap)return nullptr;
    constexpr int Samples=4;
    const float scale=20.0f/size;
    for(int y=0;y<size;++y){
        for(int x=0;x<size;++x){
            unsigned coverage=0;
            for(int row=0;row<Samples;++row)
                for(int column=0;column<Samples;++column)
                    coverage+=covered((x+(column+0.5f)/Samples)*scale,(y+(row+0.5f)/Samples)*scale);
            const DWORD alpha=(255*coverage+Samples*Samples/2)/(Samples*Samples);
            const DWORD red=((color>>16)*alpha+127)/255,green=(((color>>8)&255)*alpha+127)/255,blue=((color&255)*alpha+127)/255;
            pixels[y*size+x]=(alpha<<24)|(red<<16)|(green<<8)|blue;
        }
    }
    std::vector<BYTE> maskPixels(static_cast<size_t>((size+15)/16)*2*size,0);
    HBITMAP mask=CreateBitmap(size,size,1,1,maskPixels.data());
    HICON icon=nullptr;
    if(mask){ICONINFO iconInfo{TRUE,0,0,mask,bitmap};icon=CreateIconIndirect(&iconInfo);DeleteObject(mask);}
    DeleteObject(bitmap);return icon;
}
void UpdateTray();

bool HasFlyoutProcess(){return flyoutProcess.value!=INVALID_HANDLE_VALUE;}

void PublishFlyoutStatus(){
    if(!flyoutWindow||flyoutClosing)return;
    PostMessageW(flyoutWindow,TrayFlyout::StatusMessage,TrayFlyout::PackStatus(status.state,status.rawPercent,managerPaused),
                 static_cast<LPARAM>(status.sampledAtUtc));
}

void CloseFlyout(){
    flyoutRequested=false;
    if(flyoutWindow&&!flyoutClosing){
        flyoutClosing=true;
        PostMessageW(flyoutWindow,WM_CLOSE,0,0);
    }
}

void StartFlyout(){
    std::wstring command=L"\""+executable+L"\" "+TrayFlyout::Argument+L" "+
        std::to_wstring(reinterpret_cast<ULONG_PTR>(window))+Localization::LaunchArgument();
    STARTUPINFOW start{sizeof(start)};
    PROCESS_INFORMATION process{};
    if(!CreateProcessW(executable.c_str(),command.data(),nullptr,nullptr,FALSE,0,nullptr,directory.c_str(),&start,&process)){
        flyoutRequested=false;
        MessageBoxW(window,Localization::Get(Localization::T277),DisplayName,MB_OK|MB_ICONERROR);
        return;
    }
    CloseHandle(process.hThread);
    flyoutProcess.reset(process.hProcess);flyoutPid=process.dwProcessId;
    AllowSetForegroundWindow(flyoutPid);
}

void ReapFlyout(){
    const bool reopen=flyoutClosing&&flyoutRequested;
    DWORD exitCode=0;
    const bool failed=!flyoutClosing&&flyoutRequested&&GetExitCodeProcess(flyoutProcess.value,&exitCode)&&exitCode!=0;
    flyoutProcess.reset();flyoutWindow=nullptr;flyoutPid=0;
    flyoutRequested=false;flyoutClosing=false;
    if(closing)return;
    if(reopen){flyoutRequested=true;StartFlyout();}
    else if(failed)MessageBoxW(window,Localization::Get(Localization::T277),DisplayName,MB_OK|MB_ICONERROR);
}

void CaptureFlyoutAnchor(){
    NOTIFYICONIDENTIFIER id{sizeof(id)};id.hWnd=window;id.uID=TrayIconId;
    if(FAILED(Shell_NotifyIconGetRect(&id,&flyoutAnchor))){
        POINT cursor{};GetCursorPos(&cursor);
        flyoutAnchor={cursor.x,cursor.y,cursor.x+1,cursor.y+1};
    }
    SetWindowPos(window,nullptr,flyoutAnchor.left,flyoutAnchor.top,0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
}

void PositionFlyout(){
    AllowSetForegroundWindow(flyoutPid);
    PostMessageW(flyoutWindow,TrayFlyout::ShowMessage,
                 TrayFlyout::PackAnchorStart(flyoutAnchor),TrayFlyout::PackAnchorEnd(flyoutAnchor));
}

void ShowFlyout(bool toggle){
    if(closing)return;
    if(HasFlyoutProcess()&&WaitForSingleObject(flyoutProcess.value,0)==WAIT_OBJECT_0)ReapFlyout();
    if(flyoutWindow&&!flyoutClosing&&!IsWindow(flyoutWindow)){
        flyoutClosing=true;flyoutRequested=false;
    }
    if(toggle&&flyoutRequested){CloseFlyout();return;}
    flyoutRequested=true;
    CaptureFlyoutAnchor();
    if(!HasFlyoutProcess())StartFlyout();
    else if(flyoutWindow&&!flyoutClosing)PositionFlyout();
    if(flyoutRequested)Refresh();
}

void FlyoutReady(HWND candidate){
    DWORD pid=0;
    if(!HasFlyoutProcess()||flyoutWindow||!GetWindowThreadProcessId(candidate,&pid)||pid!=flyoutPid)return;
    flyoutWindow=candidate;
    if(!flyoutRequested){CloseFlyout();return;}
    PublishFlyoutStatus();
    PositionFlyout();
}

void ClearManagerWatch(){
    if(managerWait){UnregisterWaitEx(managerWait,INVALID_HANDLE_VALUE);managerWait=nullptr;}
    if(managerProcess){CloseHandle(managerProcess);managerProcess=nullptr;}managerPid=0;
}
VOID CALLBACK ManagerExited(void* context,BOOLEAN){
    PostMessageW(window,ManagerExitMessage,static_cast<WPARAM>(reinterpret_cast<ULONG_PTR>(context)),0);
}
bool WatchManager(HANDLE process,DWORD pid){
    if(managerProcess&&managerPid==pid&&WaitForSingleObject(managerProcess,0)==WAIT_TIMEOUT)return true;
    if(managerProcess&&WaitForSingleObject(managerProcess,0)==WAIT_TIMEOUT){SetLastError(ERROR_BUSY);return false;}
    ClearManagerWatch();
    if(!DuplicateHandle(GetCurrentProcess(),process,GetCurrentProcess(),&managerProcess,SYNCHRONIZE,FALSE,0))return false;
    managerPid=pid;
    if(!RegisterWaitForSingleObject(&managerWait,managerProcess,ManagerExited,reinterpret_cast<void*>(static_cast<ULONG_PTR>(pid)),INFINITE,WT_EXECUTEONLYONCE)){
        const DWORD error=GetLastError();managerWait=nullptr;ClearManagerWatch();SetLastError(error);return false;
    }
    return true;
}
void PauseDevice(){
    ProgramLog::Write("device_monitoring_paused","reason=manager");
    managerPaused=true;Device::generation.fetch_add(1);ResetPending();
    KillTimer(window,DeviceTimer);KillTimer(window,RefreshTimer);
    SetEvent(stopEvent);
    if(worker){CancelSynchronousIo(worker);WaitForSingleObject(worker,INFINITE);CloseHandle(worker);worker=nullptr;}
    if(deviceOwned){ReleaseMutex(deviceOwnerMutex);deviceOwned=false;}
    UpdateTray();PublishFlyoutStatus();
}
bool StartDevice(){
    if(closing)return false;
    if(worker)return true;
    if(HWND active=Handoff::FindManager(directory)){
        DWORD pid=0;HANDLE process=Handoff::OpenManagerProcess(active,directory,pid);
        bool tracked=process&&WatchManager(process,pid);if(process)CloseHandle(process);
        if(!tracked)return false;
        managerPaused=true;UpdateTray();PublishFlyoutStatus();return true;
    }
    DWORD acquired=WaitForSingleObject(deviceOwnerMutex,0);
    if(acquired!=WAIT_OBJECT_0&&acquired!=WAIT_ABANDONED){SetLastError(ERROR_BUSY);return false;}
    deviceOwned=true;managerPaused=false;ResetEvent(stopEvent);ResetEvent(Device::refresh);
    status=Device::BatteryCache::Load(settingsPath);
    Device::initial=status;Device::batteryCache.Reset(settingsPath,status);
    worker=CreateThread(nullptr,0,Device::Run,nullptr,0,nullptr);
    if(!worker){DWORD error=GetLastError();ReleaseMutex(deviceOwnerMutex);deviceOwned=false;SetLastError(error);return false;}
    ProgramLog::Write("device_monitoring_started");
    SetTimer(window,RefreshTimer,Period,nullptr);Refresh();UpdateTray();PublishFlyoutStatus();return true;
}
bool AcceptManager(HWND managerWindow,DWORD claimedPid){
    if(closing)return false;
    DWORD pid=0;HANDLE process=Handoff::OpenManagerProcess(managerWindow,directory,pid);
    if(!process)return false;
    bool accepted=pid==claimedPid&&WatchManager(process,pid);CloseHandle(process);
    if(!accepted)return false;
    PauseDevice();return true;
}
void ResumeDevice(){
    ClearManagerWatch();managerPaused=false;
    if(!StartDevice()){
        status.state=Availability::Error;status.error=GetLastError();UpdateTray();PublishFlyoutStatus();
        MessageBoxW(window,Localization::Get(Localization::T267),DisplayName,MB_OK|MB_ICONERROR);
    }
}
void OpenManager(){
    if(HWND active=Handoff::FindManager(directory)){
        DWORD pid=0;GetWindowThreadProcessId(active,&pid);
        if(!AcceptManager(active,pid)){MessageBoxW(window,Localization::Get(Localization::T268),DisplayName,MB_OK|MB_ICONERROR);return;}
        CloseFlyout();Handoff::ActivateManager(active);return;
    }
    if(managerProcess&&WaitForSingleObject(managerProcess,0)==WAIT_TIMEOUT)return;
    ClearManagerWatch();PauseDevice();
    std::wstring path=directory+L"\\"+Handoff::ManagerFilename;
    std::wstring command=L"\""+path+L"\""+Localization::LaunchArgument();
    STARTUPINFOW start{sizeof(start)};PROCESS_INFORMATION process{};
    if(!CreateProcessW(path.c_str(),command.data(),nullptr,nullptr,FALSE,0,nullptr,directory.c_str(),&start,&process)){
        DWORD error=GetLastError();ResumeDevice();
        MessageBoxW(window,(Localization::Format(Localization::T269,{{L"errorCode",std::to_wstring(error)}})).c_str(),DisplayName,MB_OK|MB_ICONERROR);return;
    }
    CloseHandle(process.hThread);
    bool tracked=WatchManager(process.hProcess,process.dwProcessId);CloseHandle(process.hProcess);
    if(!tracked){
        MessageBoxW(window,Localization::Get(Localization::T270),DisplayName,MB_OK|MB_ICONERROR);
        DestroyWindow(window);return;
    }
    CloseFlyout();
}
void UpdateTray(){
    static int iconPercent=-2,iconSize=0;
    static Level iconLevel=Level::Unknown;
    static bool iconDark=false,iconPending=true,tipPending=true;
    static Availability tipState=Availability::Unknown;
    static bool tipPaused=false;
    static int tipPercent=-2;
    const Level level=CurrentLevel();
    const int percent=DisplayPercent(),fill=level==Level::Unknown?0:percent;
    const bool lightDependent=level==Level::Normal&&dark;
    const int size=std::max(GetSystemMetricsForDpi(SM_CXSMICON,dpi),16);
    if(!trayIcon||iconPercent!=fill||iconLevel!=level||iconDark!=lightDependent||iconSize!=size){
        if(HICON icon=MakeIcon(fill,level,size)){
            if(trayIcon)DestroyIcon(trayIcon);
            trayIcon=icon;iconPercent=fill;iconLevel=level;iconDark=lightDependent;iconSize=size;iconPending=true;
        }
    }
    const bool percentTip=!managerPaused&&(status.state==Availability::Unknown||status.state==Availability::Wireless||status.state==Availability::Charging);
    const int shownPercent=percentTip?percent:-1;
    if(tipState!=status.state||tipPaused!=managerPaused||tipPercent!=shownPercent)tipPending=true;
    if(trayAdded&&!iconPending&&!tipPending)return;

    NOTIFYICONDATAW data{sizeof(data)};data.hWnd=window;data.uID=TrayIconId;data.uFlags=NIF_MESSAGE|NIF_TIP|NIF_SHOWTIP;data.uCallbackMessage=TrayMessage;
    if((!trayAdded||iconPending)&&trayIcon){data.uFlags|=NIF_ICON;data.hIcon=trayIcon;}
    std::wstring tip;
    if(managerPaused)tip=Localization::Get(Localization::T271);
    else switch(status.state){
    case Availability::Offline:tip=Localization::Get(Localization::T272);break;
    case Availability::Missing:tip=Localization::Get(Localization::T273);break;
    case Availability::Wired:tip=Localization::Get(Localization::T005);break;
    case Availability::Error:tip=Localization::Get(Localization::T274);break;
    case Availability::AwaitingBattery:tip=Localization::Get(Localization::T251);break;
    default:tip=Localization::Format(Localization::T275,{{L"percent",DisplayPercent()>=0?std::to_wstring(DisplayPercent()):std::wstring(L"--")}});break;
    }
    wcsncpy_s(data.szTip,tip.c_str(),_TRUNCATE);
    bool updated=false;
    if(!trayAdded){trayAdded=Shell_NotifyIconW(NIM_ADD,&data)!=FALSE;updated=trayAdded;if(trayAdded){data.uVersion=NOTIFYICON_VERSION_4;Shell_NotifyIconW(NIM_SETVERSION,&data);}}
    else updated=Shell_NotifyIconW(NIM_MODIFY,&data)!=FALSE;
    if(updated){iconPending=false;tipPending=false;tipState=status.state;tipPaused=managerPaused;tipPercent=shownPercent;}
}
Startup::State InspectStartup(){return Startup::Inspect(startupPath,executable,directory,L"--tray");}
void RepairStartup(){
    if(InspectStartup()==Startup::State::RepairNeeded&&FAILED(Startup::Repair(startupPath,executable,directory,L"--tray")))
        MessageBoxW(window,Localization::Get(Localization::T279),DisplayName,MB_OK|MB_ICONERROR);
}
HMENU CreateTrayMenu(){
    HMENU menu=CreatePopupMenu();
    if(!menu)return nullptr;
    MENUINFO info{sizeof(info)};info.fMask=MIM_STYLE;info.dwStyle=MNS_NOCHECK;
    SetMenuInfo(menu,&info);
    AppendMenuW(menu,MF_STRING|(managerPaused?MF_GRAYED:0),RefreshId,Localization::Get(Localization::T280));
    AppendMenuW(menu,MF_STRING,ExitId,Localization::Get(Localization::T281));
    return menu;
}
void Menu(){
    CloseFlyout();
    HMENU menu=CreateTrayMenu();if(!menu)return;
    POINT p;GetCursorPos(&p);SetForegroundWindow(window);int id=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON,p.x,p.y,0,window,nullptr);
    DestroyMenu(menu);PostMessageW(window,WM_NULL,0,0);if(id)SendMessageW(window,WM_COMMAND,id,0);
}
LRESULT CALLBACK Procedure(HWND hwnd,UINT message,WPARAM w,LPARAM l){
    if(message==taskbarCreated&&taskbarCreated){trayAdded=false;UpdateTray();return 0;}
    if(message==Handoff::RequestMessage())return AcceptManager(reinterpret_cast<HWND>(w),static_cast<DWORD>(l))?1:0;
    if(message==Handoff::StopTrayMessage()){PostMessageW(hwnd,WM_COMMAND,ExitId,0);return 1;}
    if(message==Handoff::TrayStateMessage())return managerPaused&&!worker&&!deviceOwned?2:worker&&deviceOwned?1:0;
    if(message==Handoff::NotificationsChangedMessage()){
        lowBatteryNotifications=GetPrivateProfileIntW(L"Monitoring",L"LowBatteryNotificationsEnabled",1,settingsPath.c_str())==1;
        ResetPending();return 1;
    }
    if(message==Handoff::TestNotificationMessage())return Notify(false,0,true)?1:0;
    switch(message){
    case WM_CLOSE:CloseFlyout();return 0;
    case WM_SETTINGCHANGE:dark=IsDark();UpdateTray();return 0;
    case WM_DPICHANGED:dpi=HIWORD(w);UpdateTray();return 0;
    case TrayFlyout::ReadyMessage:FlyoutReady(reinterpret_cast<HWND>(w));return 0;
    case TrayFlyout::OpenManagerMessage:
        if(flyoutWindow&&flyoutRequested&&!flyoutClosing&&reinterpret_cast<HWND>(w)==flyoutWindow)OpenManager();
        return 0;
    case TrayMessage:switch(LOWORD(l)){case NIN_SELECT:case NIN_KEYSELECT:ShowFlyout(true);break;case NIN_BALLOONUSERCLICK:ShowFlyout(false);break;case WM_CONTEXTMENU:Menu();break;}return 0;
    case ShowMessage:ShowFlyout(false);return 0;
    case ManagerExitMessage:
        if(managerProcess&&managerPid==static_cast<DWORD>(w)&&WaitForSingleObject(managerProcess,0)==WAIT_OBJECT_0)ResumeDevice();return 0;
    case WM_TIMER:if(w==DeviceTimer)KillTimer(hwnd,DeviceTimer);Refresh();return 0;
    case WM_DEVICECHANGE:if(Device::IsTargetDeviceChange(w,l)){InvalidateConnection();ResetPending();SetTimer(hwnd,DeviceTimer,600,nullptr);}return 0;
    case WM_POWERBROADCAST:if(w==PBT_APMSUSPEND){InvalidateConnection();ResetPending();}else if(w==PBT_APMRESUMEAUTOMATIC||w==PBT_APMRESUMESUSPEND){InvalidateConnection();ResetPending();SetTimer(hwnd,DeviceTimer,1000,nullptr);}return TRUE;
    case ResultMessage:{std::unique_ptr<Result> result(reinterpret_cast<Result*>(l));
        if(closing||managerPaused||!result||result->generation!=Device::generation.load())return 0;
        status=*result;
        if(status.state==Availability::Wireless)Evaluate(DisplayPercent());else ResetPending();
        UpdateTray();PublishFlyoutStatus();return 0;}
    case WM_COMMAND:
        if(LOWORD(w)==ManagerId){OpenManager();return 0;}
        if(LOWORD(w)==ExitId){DestroyWindow(hwnd);return 0;}if(LOWORD(w)==RefreshId){Refresh();return 0;}
        break;
    case WM_QUERYENDSESSION:return TRUE;
    case WM_ENDSESSION:if(w)DestroyWindow(hwnd);return 0;
    case WM_DESTROY:closing=true;CloseFlyout();ClearManagerWatch();KillTimer(hwnd,RefreshTimer);KillTimer(hwnd,DeviceTimer);SetEvent(stopEvent);if(worker){CancelSynchronousIo(worker);WaitForSingleObject(worker,INFINITE);CloseHandle(worker);worker=nullptr;}
        if(deviceOwned){ReleaseMutex(deviceOwnerMutex);deviceOwned=false;}
        {MSG pending;while(PeekMessageW(&pending,hwnd,ResultMessage,ResultMessage,PM_REMOVE)){delete reinterpret_cast<Result*>(pending.lParam);} }
        if(deviceNotice)UnregisterDeviceNotification(deviceNotice);{NOTIFYICONDATAW data{sizeof(data)};data.hWnd=hwnd;data.uID=TrayIconId;Shell_NotifyIconW(NIM_DELETE,&data);}PostQuitMessage(0);return 0;
    }return DefWindowProcW(hwnd,message,w,l);
}
#ifdef MCHOSE_UNIFIED_ENTRY
int TrayProgramMain(HINSTANCE h,HINSTANCE,PWSTR,int){
#else
int WINAPI wWinMain(HINSTANCE h,HINSTANCE,PWSTR,int){
#endif
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    mutexHandle=CreateMutexW(nullptr,FALSE,L"Local\\PeripheralMonitor.Singleton");if(!mutexHandle)return 1;
    if(GetLastError()==ERROR_ALREADY_EXISTS){if(HWND previous=FindWindowW(Handoff::TrayClass,nullptr)){DWORD pid;GetWindowThreadProcessId(previous,&pid);AllowSetForegroundWindow(pid);PostMessageW(previous,ShowMessage,0,0);}CloseHandle(mutexHandle);return 0;}
    if(FAILED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED))){MessageBoxW(nullptr,Localization::Get(Localization::T282),Localization::Get(Localization::T278),MB_OK|MB_ICONERROR);CloseHandle(mutexHandle);return 1;}
    wchar_t path[32768]{};GetModuleFileNameW(nullptr,path,ARRAYSIZE(path));executable=path;directory=executable.substr(0,executable.find_last_of(L"\\"));
    settingsPath=SettingsFile::Path(directory);
    if(const DWORD error=SettingsFile::MigrateLegacy(directory,settingsPath);error!=ERROR_SUCCESS){
        const auto message=Localization::Format(Localization::T461,{{L"errorCode",std::to_wstring(error)}});
        MessageBoxW(nullptr,message.c_str(),DisplayName,MB_OK|MB_ICONERROR);
        CloseHandle(mutexHandle);CoUninitialize();return 1;
    }
    if(GetPrivateProfileIntW(L"Monitoring",L"TrayEnabled",0,settingsPath.c_str())!=1){
        CloseHandle(mutexHandle);CoUninitialize();return 0;
    }
    Monitoring::Paths paths{executable,directory,settingsPath,{}};
    if(SUCCEEDED(Monitoring::ResolveStartupPath(paths)))startupPath=std::move(paths.startup);
    {ProgramLog::Configure(directory,settingsPath,"tray");ProgramLog::Write("program_started");}
    SetCurrentProcessExplicitAppUserModelID(TrayFlyout::AppId);Load();
    stopEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);if(!stopEvent)return 1;
    taskbarCreated=RegisterWindowMessageW(L"TaskbarCreated");WNDCLASSW wc{};wc.lpfnWndProc=Procedure;wc.hInstance=h;wc.lpszClassName=Handoff::TrayClass;wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);wc.hIcon=LoadIconW(h,MAKEINTRESOURCEW(1));RegisterClassW(&wc);
    window=CreateWindowExW(WS_EX_TOOLWINDOW,Handoff::TrayClass,DisplayName,WS_POPUP,0,0,1,1,nullptr,nullptr,h,nullptr);
    if(!window){MessageBoxW(nullptr,Localization::Get(Localization::T283),Localization::Get(Localization::T278),MB_OK|MB_ICONERROR);CloseHandle(stopEvent);CloseHandle(mutexHandle);return 1;}
    dpi=GetDpiForWindow(window);dark=IsDark();UpdateTray();
    {
        RepairStartup();
        GUID guid;HidD_GetHidGuid(&guid);DEV_BROADCAST_DEVICEINTERFACE_W filter{};filter.dbcc_size=sizeof(filter);filter.dbcc_devicetype=DBT_DEVTYP_DEVICEINTERFACE;filter.dbcc_classguid=guid;deviceNotice=RegisterDeviceNotificationW(window,&filter,DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    Device::stop=stopEvent;Device::target=window;Device::message=ResultMessage;
    Device::logDirectory=directory+L"\\batteryhistory";
    Device::refresh=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    deviceOwnerMutex=CreateMutexW(nullptr,FALSE,Handoff::MutexName(directory).c_str());
    if(!Device::refresh||!deviceOwnerMutex||!StartDevice()){
        MessageBoxW(window,Localization::Get(Localization::T284),DisplayName,MB_OK|MB_ICONERROR);
        DestroyWindow(window);
    }
    for(;;){
        const DWORD count=HasFlyoutProcess()?1:0;
        const DWORD wait=MsgWaitForMultipleObjectsEx(count,count?&flyoutProcess.value:nullptr,INFINITE,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
        if(wait==WAIT_FAILED)break;
        if(count&&wait==WAIT_OBJECT_0){ReapFlyout();continue;}
        MSG message{};
        if(!PeekMessageW(&message,nullptr,0,0,PM_REMOVE))continue;
        if(message.message==WM_QUIT)break;
        TranslateMessage(&message);DispatchMessageW(&message);
    }
    flyoutProcess.reset();
    ProgramLog::Write("program_stopped");
    if(trayIcon)DestroyIcon(trayIcon);if(deviceOwnerMutex)CloseHandle(deviceOwnerMutex);if(Device::refresh)CloseHandle(Device::refresh);CloseHandle(stopEvent);CloseHandle(mutexHandle);CoUninitialize();return 0;
}

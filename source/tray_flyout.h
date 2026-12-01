#pragma once
#include <windows.h>
#include <bit>
#include "alpha_state.h"

namespace TrayFlyout {
inline constexpr wchar_t Argument[]=L"--tray-flyout";
inline constexpr wchar_t AppId[]=L"PeripheralMonitor.Desktop";
inline constexpr UINT ReadyMessage=WM_APP+5;
inline constexpr UINT OpenManagerMessage=WM_APP+6;
inline constexpr UINT StatusMessage=WM_APP+7;
inline constexpr UINT ShowMessage=WM_APP+8;

inline constexpr int LowBatteryThreshold=20;
enum class Level { Unknown, Critical, Low, Normal };
constexpr Level BatteryLevel(MouseState::Mode state,bool managerPaused,int percent){
    if(managerPaused||state!=MouseState::Mode::Wireless)return Level::Unknown;
    if(percent<=10)return Level::Critical;
    return percent<=LowBatteryThreshold?Level::Low:Level::Normal;
}

struct Status {
    MouseState::Mode state=MouseState::Mode::Unknown;
    int rawPercent=-1;
    bool managerPaused=false;
    ULONGLONG sampledAtUtc=0;
};

constexpr WPARAM PackStatus(MouseState::Mode state,int rawPercent,bool managerPaused){
    return MAKEWPARAM(MAKEWORD(static_cast<BYTE>(state),static_cast<BYTE>(rawPercent+1)),managerPaused?1:0);
}
constexpr Status UnpackStatus(WPARAM flags,LPARAM sampledAtUtc){
    return {static_cast<MouseState::Mode>(LOBYTE(LOWORD(flags))),HIBYTE(LOWORD(flags))-1,
            HIWORD(flags)!=0,static_cast<ULONGLONG>(sampledAtUtc)};
}

// Window messages carry signed screen coordinates and the 64-bit sample time by value.
static_assert(sizeof(POINT)==sizeof(WPARAM) && sizeof(ULONGLONG)==sizeof(LPARAM));
constexpr WPARAM PackAnchorStart(const RECT& rect){return std::bit_cast<WPARAM>(POINT{rect.left,rect.top});}
constexpr LPARAM PackAnchorEnd(const RECT& rect){return std::bit_cast<LPARAM>(POINT{rect.right,rect.bottom});}
constexpr RECT UnpackAnchor(WPARAM start,LPARAM end){
    const auto leftTop=std::bit_cast<POINT>(start),rightBottom=std::bit_cast<POINT>(end);
    return {leftTop.x,leftTop.y,rightBottom.x,rightBottom.y};
}

int ProgramMain(HINSTANCE instance);
}

#include "tray_flyout.h"
#include "format.h"
#include "localization.h"
#include "manager_handoff.h"
#include "native_handle.h"
#include <dwmapi.h>
#include <shlobj.h>
#include <d2d1.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>

namespace TrayFlyout {
namespace {
using Microsoft::WRL::ComPtr;
using Availability=MouseState::Mode;
constexpr wchar_t ClassName[]=L"PeripheralMonitor.Flyout";
constexpr int ContentInset=20,PanelWidth=266,PanelHeight=166;
constexpr float RingX=205.0f,RingY=61.0f,RingRadius=37.0f,RingWidth=8.0f;
constexpr UINT_PTR DismissTimer=1;
HWND window=nullptr,trayWindow=nullptr;
DWORD trayPid=0;
UINT dpi=96;
RECT iconAnchor{};
bool dark=false,systemBackdrop=false,managerHover=false,managerFocus=false;
Status status;
ComPtr<ID2D1Factory> graphicsFactory;
ComPtr<ID2D1HwndRenderTarget> renderTarget;
ComPtr<ID2D1SolidColorBrush> colorBrush;
ComPtr<ID2D1StrokeStyle> ringStyle;
ComPtr<IDWriteFactory> textFactory;
ComPtr<IDWriteTextFormat> titleFormat,numberFormat,labelFormat;

int Scale(int value){return MulDiv(value,dpi,96);}
int DisplayPercent(){return MouseState::RelativePercent(status.rawPercent);}
bool HasVisiblePercent(){return MouseState::ShowPercent(status.state)&&DisplayPercent()>=0;}
Level CurrentLevel(){return BatteryLevel(status.state,status.managerPaused,DisplayPercent());}

std::wstring ReadTime(){
    ULARGE_INTEGER ticks{};ticks.QuadPart=status.sampledAtUtc;
    const FILETIME fileTime{ticks.LowPart,ticks.HighPart};
    SYSTEMTIME utc{},lastRead{},today{};
    if(!FileTimeToSystemTime(&fileTime,&utc)||!SystemTimeToTzSpecificLocalTime(nullptr,&utc,&lastRead))return {};
    GetLocalTime(&today);
    wchar_t text[32];wchar_t* end=text;
    if(today.wYear==lastRead.wYear&&today.wMonth==lastRead.wMonth&&today.wDay==lastRead.wDay)
        end=Format::Time(end,lastRead);
    else{
        end=Format::Number(end,lastRead.wMonth);*end++=L'/';
        end=Format::Number(end,lastRead.wDay,2);
    }
    return std::wstring(text,end);
}
std::wstring StatusLabel(){
    if(status.managerPaused)return Localization::Get(Localization::T266);
    switch(status.state){
    case Availability::Wireless:return Localization::Get(Localization::T008);
    case Availability::Wired:return Localization::Get(Localization::T005);
    case Availability::Missing:return Localization::Get(Localization::T006);
    case Availability::Charging:return Localization::Get(Localization::T250);
    case Availability::AwaitingBattery:return Localization::Get(Localization::T009);
    case Availability::Offline:return status.sampledAtUtc?Localization::Format(Localization::T248,{{L"time",ReadTime()}}):Localization::Get(Localization::T249);
    case Availability::Error:return Localization::Get(Localization::T046);
    default:return Localization::Get(Localization::T252);
    }
}
bool IsDark(){DWORD value=1,size=sizeof(value);RegGetValueW(HKEY_CURRENT_USER,L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",L"AppsUseLightTheme",RRF_RT_REG_DWORD,nullptr,&value,&size);return value==0;}
HRESULT InitializeGraphics(){
    if(graphicsFactory)return S_OK;
    ComPtr<ID2D1Factory> factory;
    HRESULT hr=D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,factory.GetAddressOf());if(FAILED(hr))return hr;
    D2D1_STROKE_STYLE_PROPERTIES stroke=D2D1::StrokeStyleProperties();
    stroke.startCap=stroke.endCap=D2D1_CAP_STYLE_ROUND;
    hr=factory->CreateStrokeStyle(stroke,nullptr,0,ringStyle.GetAddressOf());
    if(SUCCEEDED(hr))graphicsFactory=std::move(factory);
    return hr;
}
HRESULT InitializeTextResources(){
    if(textFactory)return S_OK;
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteTextFormat> title,number,label;
    HRESULT hr=DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,__uuidof(IDWriteFactory),reinterpret_cast<IUnknown**>(factory.GetAddressOf()));if(FAILED(hr))return hr;
    auto format=[&](float size,DWRITE_FONT_WEIGHT weight,ComPtr<IDWriteTextFormat>& target){
        HRESULT result=factory->CreateTextFormat(Localization::IsEnglish()?L"Segoe UI":L"Microsoft YaHei",nullptr,weight,DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,size,Localization::LanguageTag(),target.GetAddressOf());
        if(SUCCEEDED(result)){target->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);target->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);}return result;
    };
    if(FAILED(hr=format(14,DWRITE_FONT_WEIGHT_SEMI_BOLD,title)))return hr;
    if(FAILED(hr=format(44,DWRITE_FONT_WEIGHT_SEMI_BOLD,number)))return hr;
    if(FAILED(hr=format(12,DWRITE_FONT_WEIGHT_NORMAL,label)))return hr;
    textFactory=std::move(factory);titleFormat=std::move(title);numberFormat=std::move(number);labelFormat=std::move(label);
    return S_OK;
}
struct Palette { D2D1_COLOR_F background,foreground,secondary,track; };
D2D1_COLOR_F Color(unsigned value){return D2D1::ColorF(((value>>16)&255)/255.0f,((value>>8)&255)/255.0f,(value&255)/255.0f);}
Palette Colors(){return dark?Palette{Color(0x0b0b0d),Color(0xf5f5f7),Color(0xa6a6ac),Color(0x48484d)}
    :Palette{Color(0xf3f4f6),Color(0x202124),Color(0x686a70),Color(0xe4e6e9)};}
void Theme(){
    dark=IsDark();BOOL use=dark;DwmSetWindowAttribute(window,DWMWA_USE_IMMERSIVE_DARK_MODE,&use,sizeof(use));
    DWM_WINDOW_CORNER_PREFERENCE corner=DWMWCP_ROUND;DwmSetWindowAttribute(window,DWMWA_WINDOW_CORNER_PREFERENCE,&corner,sizeof(corner));
    COLORREF border=dark?RGB(53,53,58):RGB(226,228,232);DwmSetWindowAttribute(window,DWMWA_BORDER_COLOR,&border,sizeof(border));
    DWM_SYSTEMBACKDROP_TYPE type=DWMSBT_TRANSIENTWINDOW;
    bool enabled=SUCCEEDED(DwmSetWindowAttribute(window,DWMWA_SYSTEMBACKDROP_TYPE,&type,sizeof(type)));
    if(enabled){MARGINS margins{-1,-1,-1,-1};enabled=SUCCEEDED(DwmExtendFrameIntoClientArea(window,&margins));}
    if(!enabled){type=DWMSBT_NONE;DwmSetWindowAttribute(window,DWMWA_SYSTEMBACKDROP_TYPE,&type,sizeof(type));}
    if(enabled!=systemBackdrop){systemBackdrop=enabled;colorBrush.Reset();renderTarget.Reset();}
    InvalidateRect(window,nullptr,FALSE);
}
HRESULT Resources(){
    if(renderTarget)return S_OK;
    HRESULT hr=InitializeGraphics();if(FAILED(hr))return hr;
    hr=InitializeTextResources();if(FAILED(hr))return hr;
    RECT area{};GetClientRect(window,&area);
    auto format=D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,systemBackdrop?D2D1_ALPHA_MODE_PREMULTIPLIED:D2D1_ALPHA_MODE_IGNORE);
    auto properties=D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,format);
    hr=graphicsFactory->CreateHwndRenderTarget(properties,D2D1::HwndRenderTargetProperties(window,D2D1::SizeU(area.right,area.bottom)),renderTarget.GetAddressOf());
    if(FAILED(hr))return hr;
    renderTarget->SetDpi(static_cast<float>(dpi),static_cast<float>(dpi));
    hr=renderTarget->CreateSolidColorBrush(Color(0xffffff),colorBrush.GetAddressOf());
    if(FAILED(hr))renderTarget.Reset();
    return hr;
}
void DrawLabel(const std::wstring& value,IDWriteTextFormat* format,float left,float top,float right,float bottom,D2D1_COLOR_F color){
    colorBrush->SetColor(color);renderTarget->DrawText(value.c_str(),static_cast<UINT32>(value.size()),format,D2D1::RectF(left,top,right,bottom),colorBrush.Get());
}
void Paint(){
    PAINTSTRUCT ps;BeginPaint(window,&ps);
    if(!IsWindowVisible(window)){EndPaint(window,&ps);return;}
    if(SUCCEEDED(Resources())){
        Palette palette=Colors();renderTarget->BeginDraw();renderTarget->Clear(systemBackdrop?D2D1::ColorF(0,0,0,0):palette.background);
        if(systemBackdrop){colorBrush->SetColor(dark?D2D1::ColorF(0.035f,0.035f,0.045f,0.58f):D2D1::ColorF(0.97f,0.97f,0.98f,0.72f));renderTarget->FillRectangle(D2D1::RectF(0,0,PanelWidth,PanelHeight),colorBrush.Get());}
        DrawLabel(Localization::Get(Localization::T040),titleFormat.Get(),ContentInset,14,RingX-RingRadius-ContentInset,38,palette.foreground);
        std::wstring value=HasVisiblePercent()?std::to_wstring(DisplayPercent())+L"%":L"--%";
        DrawLabel(value,numberFormat.Get(),ContentInset,34,RingX-RingRadius-ContentInset,87,palette.foreground);
        std::wstring label=StatusLabel();
        Level current=CurrentLevel();
        D2D1_COLOR_F level=current==Level::Unknown?palette.secondary:current==Level::Critical?Color(dark?0xff686e:0xd1434c):current==Level::Low?Color(dark?0xf4b54b:0xb7791e):Color(dark?0x42d47c:0x168f57);
        D2D1_COLOR_F stateColor=status.state==Availability::Missing||status.state==Availability::Error?Color(dark?0xff686e:0xd1434c):palette.secondary;
        if(status.state==Availability::Charging)stateColor=Color(dark?0x42d47c:0x168f57);
        DrawLabel(label,labelFormat.Get(),ContentInset,86,RingX-RingRadius-ContentInset,122,stateColor);
        auto ring=D2D1::Ellipse(D2D1::Point2F(RingX,RingY),RingRadius,RingRadius);
        colorBrush->SetColor(palette.track);renderTarget->DrawEllipse(ring,colorBrush.Get(),RingWidth);
        if(HasVisiblePercent()){
            colorBrush->SetColor(level);
            if(DisplayPercent()==100)renderTarget->DrawEllipse(ring,colorBrush.Get(),RingWidth);
            else if(DisplayPercent()==0)renderTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(RingX,RingY-RingRadius),RingWidth/2,RingWidth/2),colorBrush.Get());
            else if(DisplayPercent()>0){
                ComPtr<ID2D1PathGeometry> path;ComPtr<ID2D1GeometrySink> sink;
                if(SUCCEEDED(graphicsFactory->CreatePathGeometry(path.GetAddressOf()))&&SUCCEEDED(path->Open(sink.GetAddressOf()))){
                    float angle=static_cast<float>(DisplayPercent())*6.2831853f/100.0f;
                    sink->BeginFigure(D2D1::Point2F(RingX,RingY-RingRadius),D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(RingX+RingRadius*std::sin(angle),RingY-RingRadius*std::cos(angle)),D2D1::SizeF(RingRadius,RingRadius),0,D2D1_SWEEP_DIRECTION_CLOCKWISE,DisplayPercent()>50?D2D1_ARC_SIZE_LARGE:D2D1_ARC_SIZE_SMALL));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if(SUCCEEDED(sink->Close()))renderTarget->DrawGeometry(path.Get(),colorBrush.Get(),RingWidth,ringStyle.Get());
                }
            }
        }
        if(status.state==Availability::Charging){
            ComPtr<ID2D1PathGeometry> path;ComPtr<ID2D1GeometrySink> sink;
            if(SUCCEEDED(graphicsFactory->CreatePathGeometry(path.GetAddressOf()))&&SUCCEEDED(path->Open(sink.GetAddressOf()))){
                sink->BeginFigure(D2D1::Point2F(RingX+4,RingY-19),D2D1_FIGURE_BEGIN_FILLED);
                const D2D1_POINT_2F points[]={{RingX-12,RingY+3},{RingX-2,RingY+3},{RingX-5,RingY+19},{RingX+12,RingY-4},{RingX+2,RingY-4}};
                sink->AddLines(points,ARRAYSIZE(points));sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                if(SUCCEEDED(sink->Close())){colorBrush->SetColor(Color(dark?0x42d47c:0x168f57));renderTarget->FillGeometry(path.Get(),colorBrush.Get());}
            }
        }
        colorBrush->SetColor(dark?D2D1::ColorF(1,1,1,0.20f):D2D1::ColorF(0,0,0,0.18f));renderTarget->DrawLine(D2D1::Point2F(ContentInset,122),D2D1::Point2F(PanelWidth-ContentInset,122),colorBrush.Get(),1);
        if(managerHover||managerFocus){colorBrush->SetColor(dark?D2D1::ColorF(1,1,1,0.10f):D2D1::ColorF(0,0,0,0.06f));renderTarget->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(8,127,PanelWidth-8,159),5,5),colorBrush.Get());}
        DrawLabel(Localization::Get(Localization::T276),labelFormat.Get(),ContentInset,128,220,158,palette.foreground);
        DrawLabel(L">",labelFormat.Get(),239,128,250,158,palette.secondary);
        HRESULT hr=renderTarget->EndDraw();if(hr==D2DERR_RECREATE_TARGET){colorBrush.Reset();renderTarget.Reset();InvalidateRect(window,nullptr,FALSE);}
    }
    EndPaint(window,&ps);
}
void Show(const RECT& anchor){
    iconAnchor=anchor;
    const HMONITOR monitor=MonitorFromRect(&anchor,MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(monitor,&info);
    SetWindowPos(window,nullptr,anchor.left,anchor.top,0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
    dpi=GetDpiForWindow(window);
    if(renderTarget)renderTarget->SetDpi(static_cast<float>(dpi),static_cast<float>(dpi));
    const int width=Scale(PanelWidth),height=Scale(PanelHeight),gap=Scale(10);
    int x=anchor.right-width,y=anchor.top-height-gap;
    if(y<info.rcWork.top)y=anchor.bottom+gap;
    x=std::clamp<LONG>(x,info.rcWork.left,std::max(info.rcWork.left,info.rcWork.right-width));
    y=std::clamp<LONG>(y,info.rcWork.top,std::max(info.rcWork.top,info.rcWork.bottom-height));
    SetWindowPos(window,HWND_TOPMOST,x,y,width,height,SWP_SHOWWINDOW);
    if(systemBackdrop){MARGINS margins{-1,-1,-1,-1};DwmExtendFrameIntoClientArea(window,&margins);}
    SetForegroundWindow(window);SetFocus(window);
}
void RequestManager(){
    AllowSetForegroundWindow(trayPid);
    PostMessageW(trayWindow,OpenManagerMessage,reinterpret_cast<WPARAM>(window),0);
}
LRESULT CALLBACK Procedure(HWND hwnd,UINT message,WPARAM w,LPARAM l){
    switch(message){
    case WM_NCCREATE:window=hwnd;break;
    case WM_NCDESTROY:window=nullptr;break;
    case StatusMessage:
        status=UnpackStatus(w,l);
        InvalidateRect(hwnd,nullptr,FALSE);return 0;
    case ShowMessage:Show(UnpackAnchor(w,l));return 0;
    case WM_NCCALCSIZE:if(w)return 0;break;
    case WM_PAINT:Paint();return 0;
    case WM_ERASEBKGND:return 1;
    case WM_ACTIVATE:
        KillTimer(hwnd,DismissTimer);
        if(LOWORD(w)==WA_INACTIVE&&IsWindowVisible(hwnd)){
            POINT cursor{};
            // Give the tray click time to toggle the flyout after activation leaves it.
            if(GetCursorPos(&cursor)&&PtInRect(&iconAnchor,cursor)&&SetTimer(hwnd,DismissTimer,GetDoubleClickTime(),nullptr))return 0;
            PostMessageW(hwnd,WM_CLOSE,0,0);
        }
        return 0;
    case WM_TIMER:
        if(w==DismissTimer){KillTimer(hwnd,DismissTimer);if(GetForegroundWindow()!=hwnd)DestroyWindow(hwnd);return 0;}
        break;
    case WM_CLOSE:DestroyWindow(hwnd);return 0;
    case WM_KEYDOWN:
        if(w==VK_ESCAPE){DestroyWindow(hwnd);return 0;}
        if(w==VK_TAB){managerFocus=!managerFocus;InvalidateRect(hwnd,nullptr,FALSE);return 0;}
        if((w==VK_RETURN||w==VK_SPACE)&&managerFocus){RequestManager();return 0;}
        break;
    case WM_MOUSEMOVE:{
        const int y=GET_Y_LPARAM(l);
        const bool hover=y>=Scale(123)&&y<Scale(PanelHeight);
        if(hover!=managerHover){
            managerHover=hover;InvalidateRect(hwnd,nullptr,FALSE);
            if(hover){TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,hwnd,0};TrackMouseEvent(&track);}
        }
        return 0;}
    case WM_MOUSELEAVE:managerHover=false;InvalidateRect(hwnd,nullptr,FALSE);return 0;
    case WM_SETCURSOR:
        if(LOWORD(l)==HTCLIENT&&managerHover){SetCursor(LoadCursorW(nullptr,IDC_HAND));return TRUE;}
        break;
    case WM_LBUTTONUP:
        if(GET_Y_LPARAM(l)>=Scale(123)&&GET_Y_LPARAM(l)<Scale(PanelHeight)){RequestManager();return 0;}
        break;
    case WM_SETTINGCHANGE:Theme();return 0;
    case WM_DPICHANGED:{
        dpi=HIWORD(w);
        if(renderTarget)renderTarget->SetDpi(static_cast<float>(dpi),static_cast<float>(dpi));
        const auto suggested=reinterpret_cast<const RECT*>(l);
        SetWindowPos(hwnd,nullptr,suggested->left,suggested->top,Scale(PanelWidth),Scale(PanelHeight),SWP_NOZORDER|SWP_NOACTIVATE);
        InvalidateRect(hwnd,nullptr,FALSE);return 0;}
    case WM_SIZE:
        if(renderTarget&&LOWORD(l)&&HIWORD(l))renderTarget->Resize(D2D1::SizeU(LOWORD(l),HIWORD(l)));
        return 0;
    case WM_DESTROY:PostQuitMessage(0);return 0;
    }
    return DefWindowProcW(hwnd,message,w,l);
}

NativeHandle OpenTray(){
    const auto argument=ProgramMode::ArgumentValue(Argument);
    if(argument.empty())return {};
    wchar_t* end=nullptr;
    const auto address=std::wcstoull(argument.c_str(),&end,10);
    if(!address||*end)return {};
    trayWindow=reinterpret_cast<HWND>(static_cast<ULONG_PTR>(address));
    wchar_t className[ARRAYSIZE(Handoff::TrayClass)]{};
    if(!GetClassNameW(trayWindow,className,ARRAYSIZE(className))||wcscmp(className,Handoff::TrayClass)!=0)return {};
    GetWindowThreadProcessId(trayWindow,&trayPid);
    NativeHandle tray(OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,trayPid));
    if(!tray.value)return {};

    wchar_t executable[32768]{};
    const DWORD length=GetModuleFileNameW(nullptr,executable,ARRAYSIZE(executable));
    if(!length||length>=ARRAYSIZE(executable))return {};
    auto separator=wcsrchr(executable,L'\\');
    if(!separator)return {};
    *separator=L'\0';
    if(!Handoff::ProcessMatches(tray.value,executable,separator+1))return {};
    return tray;
}
}

int ProgramMain(HINSTANCE instance){
    const auto tray=OpenTray();
    if(tray.value==INVALID_HANDLE_VALUE)return 1;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if(FAILED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED)))return 1;
    SetCurrentProcessExplicitAppUserModelID(AppId);
    WNDCLASSW type{};
    type.lpfnWndProc=Procedure;type.hInstance=instance;type.lpszClassName=ClassName;
    type.hCursor=LoadCursorW(nullptr,IDC_ARROW);type.hIcon=LoadIconW(instance,MAKEINTRESOURCEW(1));
    int result=1;
    if(RegisterClassW(&type)){
        window=CreateWindowExW(WS_EX_TOOLWINDOW,ClassName,L"G3 Companion",WS_POPUP|WS_CAPTION,
                               0,0,PanelWidth,PanelHeight,nullptr,nullptr,instance,nullptr);
    }
    if(window&&SUCCEEDED(InitializeGraphics())&&SUCCEEDED(InitializeTextResources())){
        Theme();
        if(PostMessageW(trayWindow,ReadyMessage,reinterpret_cast<WPARAM>(window),0)){
            result=0;
            bool running=true;
            while(running){
                const DWORD wait=MsgWaitForMultipleObjectsEx(1,&tray.value,INFINITE,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
                if(wait!=WAIT_OBJECT_0+1){if(wait==WAIT_FAILED)result=1;break;}
                MSG message{};
                while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){
                    if(message.message==WM_QUIT){running=false;break;}
                    TranslateMessage(&message);DispatchMessageW(&message);
                }
            }
        }
    }
    if(IsWindow(window))DestroyWindow(window);
    colorBrush.Reset();renderTarget.Reset();ringStyle.Reset();graphicsFactory.Reset();
    titleFormat.Reset();numberFormat.Reset();labelFormat.Reset();textFactory.Reset();
    CoUninitialize();
    return result;
}
}

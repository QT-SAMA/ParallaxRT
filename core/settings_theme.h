#include "core/localization_catalog.h"
#pragma once
#include "parallaxrt_version.h"

#include <windows.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <uxtheme.h>
#include <dwmapi.h>
#include <cmath>
#include "embedded_page.h"
#include "diagnostics/ui_latency.h"

namespace parallaxrt {

// Presentation only. Native controls retain focus, keyboard and notification behavior.
class SettingsTheme {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID2D1Factory> factory_;
    Ptr<IDWriteFactory> textFactory_;
    Ptr<ID2D1DCRenderTarget> target_;
    Ptr<ID2D1SolidColorBrush> brush_;
    HFONT font_ = nullptr;
    HBRUSH background_ = CreateSolidBrush(RGB(16, 25, 37));
    float scale_ = 1;
    float segmentPosition_ = 0, segmentFrom_ = 0, segmentTarget_ = 0;
    ULONGLONG segmentStarted_ = 0;
    int segmentSelection_ = 0;
    struct Interaction { float light=0, from=0, goal=0,slot=0,slotFrom=0,slotGoal=0; ULONGLONG started=0,slotStarted=0; bool hot=false, pressed=false; };
    std::unordered_map<HWND,Interaction> interactions_;
    std::unordered_map<HWND,std::wstring> tipTexts_;
    struct TipEntry { HWND owner=nullptr;std::wstring text; };
    std::unordered_map<HWND,TipEntry> tips_;
    HWND hint_=nullptr,hoverTip_=nullptr;
    POINT hintPoint_{};
    static constexpr UINT_PTR TipTimer=0x7a13,TipExpiry=0x7a14;
    static constexpr UINT_PTR MotionTimer=0x7a11;
    static UINT32 blend(UINT32 a,UINT32 b,float t) {
        auto component=[&](int shift){return UINT32(((a>>shift)&255)*(1-t)+((b>>shift)&255)*t);};
        return (component(16)<<16)|(component(8)<<8)|component(0);
    }
    void animate(HWND hwnd,bool hot,bool pressed) {
        auto& state=interactions_[hwnd];
        if(state.hot==hot && state.pressed==pressed)return;
        state.hot=hot;state.pressed=pressed;state.from=state.light;state.goal=hot?1.f:0.f;
        BOOL enabled=TRUE;SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&enabled,0);
        state.started=enabled?GetTickCount64():0;
        if(enabled)SetTimer(hwnd,MotionTimer,16,nullptr);else state.light=state.goal;
        InvalidateRect(hwnd,nullptr,FALSE);
    }
public:
    enum Kind { Label, Button, Check, Slider, Combo, Progress, Segments, Badge, Status, Edit, Presets };
    static constexpr UINT SetSegment = WM_APP + 300;
    static constexpr UINT GetSegment = WM_APP + 301;
    SettingsTheme() {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(textFactory_.GetAddressOf()));
    }
    ~SettingsTheme() { if(hint_)DestroyWindow(hint_); if (font_) DeleteObject(font_); DeleteObject(background_); }
    SettingsTheme(const SettingsTheme&) = delete;
    SettingsTheme& operator=(const SettingsTheme&) = delete;
    void dpi(UINT dpi) {
        if(font_ && scale_==dpi/96.f)return;
        scale_ = dpi / 96.f;
        if (font_) DeleteObject(font_);
        font_ = CreateFontW(-MulDiv(12, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE,
            FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    }
    HFONT font() const { return font_; }
    HBRUSH background() const { return background_; }
    int px(int v) const { return static_cast<int>(v * scale_ + .5f); }
    bool begin(HDC dc, RECT rc) {
        if (!factory_ || !textFactory_) return false;
        if (!target_) {
            auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
            if (FAILED(factory_->CreateDCRenderTarget(&props, target_.GetAddressOf()))) return false;
            if (FAILED(target_->CreateSolidColorBrush(D2D1::ColorF(0xffffff), brush_.GetAddressOf()))) {
                target_.Reset(); return false;
            }
        }
        if (FAILED(target_->BindDC(dc, &rc))) return false;
        target_->BeginDraw();
        target_->SetTransform(D2D1::Matrix3x2F::Scale(scale_, scale_));
        return true;
    }
    void end() {
        if (target_->EndDraw() == D2DERR_RECREATE_TARGET) { brush_.Reset(); target_.Reset(); }
    }
    void box(float x, float y, float w, float h, UINT32 color, float radius = 0, bool outline = false) {
        brush_->SetColor(D2D1::ColorF(color));
        auto r = D2D1::RoundedRect(D2D1::RectF(x,y,x+w,y+h),radius,radius);
        if (outline) target_->DrawRoundedRectangle(r,brush_.Get());
        else target_->FillRoundedRectangle(r,brush_.Get());
    }
    void text(const std::wstring& value, float x, float y, float w, float h,
              float size = 12, UINT32 color = 0xe2e8f0, bool bold = false, bool italic = false, bool center = false, bool wrap = false) {
        Ptr<IDWriteTextFormat> format;
        if (FAILED(textFactory_->CreateTextFormat(L"Segoe UI", nullptr,
            bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", format.GetAddressOf()))) return;
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        format->SetTextAlignment(center ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
        format->SetWordWrapping(wrap?DWRITE_WORD_WRAPPING_WRAP:DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER,0,0};
        Ptr<IDWriteInlineObject> ellipsis;
        textFactory_->CreateEllipsisTrimmingSign(format.Get(),ellipsis.GetAddressOf());
        format->SetTrimming(&trim,ellipsis.Get());
        brush_->SetColor(D2D1::ColorF(color));
        target_->DrawText(value.c_str(),static_cast<UINT32>(value.size()),format.Get(),
            D2D1::RectF(x,y,x+w,y+h),brush_.Get(),D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    void gradient(float x,float y,float w,float h,float radius) {
        D2D1_GRADIENT_STOP stops[] = {{0,D2D1::ColorF(0x00d7e8)},{1,D2D1::ColorF(0xf71963)}};
        Ptr<ID2D1GradientStopCollection> collection;
        Ptr<ID2D1LinearGradientBrush> gradientBrush;
        if (FAILED(target_->CreateGradientStopCollection(stops,2,collection.GetAddressOf()))) return;
        if (FAILED(target_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
            D2D1::Point2F(x,y),D2D1::Point2F(x+w,y)),collection.Get(),gradientBrush.GetAddressOf()))) return;
        target_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x,y,x+w,y+h),radius,radius),gradientBrush.Get());
    }
    void glow(float x,float y,float radius,UINT32 color) {
        D2D1_GRADIENT_STOP stops[] = {{0,D2D1::ColorF(color,.18f)},{1,D2D1::ColorF(color,0)}};
        Ptr<ID2D1GradientStopCollection> collection;
        Ptr<ID2D1RadialGradientBrush> radial;
        if (FAILED(target_->CreateGradientStopCollection(stops,2,collection.GetAddressOf()))) return;
        if (FAILED(target_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(
            D2D1::Point2F(x,y),D2D1::Point2F(0,0),radius,radius),collection.Get(),radial.GetAddressOf()))) return;
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x,y),radius,radius),radial.Get());
    }
    void card(float x,float y,float w,float h) {
        D2D1_GRADIENT_STOP stops[]={{0,D2D1::ColorF(0x122330)},{1,D2D1::ColorF(0x0e1823)}};
        Ptr<ID2D1GradientStopCollection> collection;Ptr<ID2D1LinearGradientBrush> material;
        if(SUCCEEDED(target_->CreateGradientStopCollection(stops,2,collection.GetAddressOf()))&&
            SUCCEEDED(target_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(x,y),D2D1::Point2F(x+w,y+h)),collection.Get(),material.GetAddressOf())))
            target_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x,y,x+w,y+h),12,12),material.Get());
        else box(x,y,w,h,0x101925,12);
        box(x+.5f,y+.5f,w-1,h-1,0x2b4356,12,true);
        box(x+16,y+1,w-32,1,0x304b5e);
    }
    void controlBackdrop(HWND hwnd) {
        target_->Clear(D2D1::ColorF(0x0b1018));
        HWND parent=GetParent(hwnd);RECT r{},child{};GetClientRect(parent,&r);GetWindowRect(hwnd,&child);
        MapWindowPoints(nullptr,parent,reinterpret_cast<POINT*>(&child),2);
        const float width=r.right/scale_,height=r.bottom/scale_,x=child.left/scale_,y=child.top/scale_;
        wchar_t name[96]{};GetClassNameW(parent,name,96);
        float left=0,top=0,w=0,h=0;
        if(wcscmp(name,L"ParallaxRT.HomePage")==0) {
            const float column=(width-16)/2;left=x<column+16?0:column+16;top=0;w=column;h=height;
        } else if(wcscmp(name,L"ParallaxRTSettingsWindowClass")==0) {
            if(y<48){target_->Clear(D2D1::ColorF(0x0b121c));return;}
            if(y>=height-58)return;
            const float column=(width-48)/2,right=32+column;
            left=x<right?16:right;top=62;w=column;h=height-120;
        } else if(wcscmp(name,L"ParallaxRTAdvancedSettings")==0) {
            if(y<44&&!embeddedPage(parent)){target_->Clear(D2D1::ColorF(0x0b121c));return;}
            if(embeddedPage(parent)){float offset=float(embeddedOffset(parent));left=x<448+offset?16+offset:448+offset;top=12;}else{left=x<448?16.f:448.f;top=56;}w=416;h=324;
        } else {
            if(y<44&&!embeddedPage(parent)){target_->Clear(D2D1::ColorF(0x0b121c));return;}
            if(y>=height-58)return;
            left=12;top=embeddedPage(parent)?10.f:54.f;w=width-24;h=height-(embeddedPage(parent)?76.f:120.f);
        }
        // Reuse the exact parent material in parent coordinates, avoiding opaque label/slider strips.
        card(left-x,top-y,w,h);
    }
    // Shared vector pictograms remain crisp at any Windows scale factor.
    void icon(int type,float x,float y,float size,UINT32 color=0x00d7e8) {
        brush_->SetColor(D2D1::ColorF(color));float unit=size/24;
        auto line=[&](float a,float b,float c,float d){target_->DrawLine(D2D1::Point2F(x+a*unit,y+b*unit),D2D1::Point2F(x+c*unit,y+d*unit),brush_.Get(),1.6f*unit);};
        auto circle=[&](float cx,float cy,float r){target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x+cx*unit,y+cy*unit),r*unit,r*unit),brush_.Get(),1.6f*unit);};
        auto arc=[&](float radius,float start,float end){for(float t=start;t<end;t+=.12f){float next=(std::min)(t+.12f,end);line(12+std::cos(t)*radius,12+std::sin(t)*radius,12+std::cos(next)*radius,12+std::sin(next)*radius);}};
        if(type==1){line(3,3,21,3);line(21,3,21,21);line(21,21,3,21);line(3,21,3,3);line(8,3,8,21);line(16,3,16,21);for(int i=7;i<21;i+=5){line(3,float(i),8,float(i));line(16,float(i),21,float(i));}}
        if(type==2){circle(12,11,2);line(12,13,8,22);line(12,13,16,22);arc(7,2.5f,3.8f);arc(7,-.7f,.7f);arc(11,2.5f,3.8f);arc(11,-.7f,.7f);}
        if(type==3){circle(12,12,6);circle(12,12,2);for(int i=0;i<8;++i){float t=i*.785398f;line(12+std::cos(t)*7,12+std::sin(t)*7,12+std::cos(t)*10,12+std::sin(t)*10);}}
        if(type==4){arc(8,-2.5f,2.5f);line(5,2,5,8);line(5,8,11,8);}
        if(type==5){line(8,4,20,12);line(20,12,8,20);line(8,20,8,4);}
        if(type==6){line(5,5,19,5);line(19,5,19,19);line(19,19,5,19);line(5,19,5,5);}
        if(type==7){box(x+8*unit,y+7*unit,12*unit,14*unit,color,2*unit,true);line(15,3,4,3);line(4,3,4,17);}
        if(type==8){box(x+6*unit,y+6*unit,12*unit,12*unit,color,2*unit,true);for(int i=8;i<18;i+=4){line(float(i),2,float(i),6);line(float(i),18,float(i),22);line(2,float(i),6,float(i));line(18,float(i),22,float(i));}}
        if(type==10){line(10,4,2,12);line(2,12,10,20);line(2,12,22,12);}
        if(type==9){line(2,12,7,6);line(7,6,17,6);line(17,6,22,12);line(22,12,17,18);line(17,18,7,18);line(7,18,2,12);circle(12,12,3.5f);}
    }
    void chrome(float width) {
        box(1,1,width-2,42,0x0b121c,10);box(16,42,width-32,1,0x263b4b);
        text(L"ParallaxRT",22,4,140,34,19,0x00d7e8,true,true);
        text(L"ParallaxRT",25,4,140,34,19,0xf71963,true,true);
        text(L"ParallaxRT",23,4,140,34,19,0xffffff,true,true);
        text(PARALLAXRT_VERSION_TEXT,166,6,100,30,11,0x9db5ca);
    }
    void installChrome(HWND hwnd) {
        if(GetPropW(hwnd,L"ParallaxRT.Chrome")) {
            RECT r{};GetClientRect(hwnd,&r);
            for(int i=0;i<2;++i)SetWindowPos(GetDlgItem(hwnd,0x6f00+i),nullptr,r.right-px(82-i*38),px(8),px(30),px(27),SWP_NOZORDER|SWP_NOACTIVATE);
            return;
        }
        RECT client{};GetClientRect(hwnd,&client);
        SetPropW(hwnd,L"ParallaxRT.Chrome",reinterpret_cast<HANDLE>(1));
        SetWindowSubclass(hwnd,chromeProc,1,reinterpret_cast<DWORD_PTR>(this));
        SetWindowLongPtrW(hwnd,GWL_STYLE,(GetWindowLongPtrW(hwnd,GWL_STYLE)&~WS_CAPTION)|WS_CLIPCHILDREN);
        EnumChildWindows(hwnd,[](HWND child,LPARAM parameter)->BOOL {
            HWND parent=reinterpret_cast<HWND>(parameter);if(GetParent(child)!=parent)return TRUE;
            RECT r{};GetWindowRect(child,&r);MapWindowPoints(nullptr,parent,reinterpret_cast<POINT*>(&r),2);
            SetWindowPos(child,nullptr,r.left,r.top+MulDiv(44,GetDpiForWindow(parent),96),0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);return TRUE;
        },reinterpret_cast<LPARAM>(hwnd));
        SetWindowPos(hwnd,nullptr,0,0,client.right,client.bottom+px(44),SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
        for(int i=0;i<2;++i) {
            HWND button=CreateWindowExW(0,L"BUTTON",i?L"×":L"−",WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_PUSHBUTTON,
                client.right-px(82-i*38),px(8),px(30),px(27),hwnd,reinterpret_cast<HMENU>(INT_PTR(0x6f00+i)),GetModuleHandleW(nullptr),nullptr);
            attach(button,Button);
        }
        DWORD border=0xfffffffe,corners=2;DwmSetWindowAttribute(hwnd,34,&border,sizeof(border));DwmSetWindowAttribute(hwnd,33,&corners,sizeof(corners));
        InvalidateRect(hwnd,nullptr,FALSE);
    }
    void removeChrome(HWND hwnd) {
        if(!GetPropW(hwnd,L"ParallaxRT.Chrome"))return;
        RemoveWindowSubclass(hwnd,chromeProc,1);RemovePropW(hwnd,L"ParallaxRT.Chrome");
        for(int id:{0x6f00,0x6f01})if(HWND button=GetDlgItem(hwnd,id))DestroyWindow(button);
        for(HWND child=GetWindow(hwnd,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)){RECT r{};GetWindowRect(child,&r);MapWindowPoints(nullptr,hwnd,reinterpret_cast<POINT*>(&r),2);SetWindowPos(child,nullptr,r.left,r.top-px(44),0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);}
    }
    static LRESULT CALLBACK chromeProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        auto* theme=reinterpret_cast<SettingsTheme*>(data);
        if(msg==WM_NCCALCSIZE||msg==WM_NCPAINT)return 0;
        if(msg==WM_NCACTIVATE)return DefWindowProcW(hwnd,msg,wp,-1);
        if(msg==WM_ACTIVATE){if(LOWORD(wp)==WA_INACTIVE)theme->hideHint();InvalidateRect(hwnd,nullptr,FALSE);}
        if(msg==WM_CLOSE)theme->hideHint();
        if(msg==WM_NCHITTEST) {
            POINT point{static_cast<short>(LOWORD(lp)),static_cast<short>(HIWORD(lp))};ScreenToClient(hwnd,&point);
            RECT r{};GetClientRect(hwnd,&r);if(point.y>=0&&point.y<theme->px(42)&&point.x<r.right-theme->px(88))return HTCAPTION;
        }
        if(msg==WM_COMMAND&&HIWORD(wp)==BN_CLICKED) {
            if(LOWORD(wp)==0x6f00){ShowWindow(hwnd,SW_MINIMIZE);return 0;}
            if(LOWORD(wp)==0x6f01){SendMessageW(hwnd,WM_CLOSE,0,0);return 0;}
        }
        if(msg==WM_NCDESTROY){RemovePropW(hwnd,L"ParallaxRT.Chrome");RemoveWindowSubclass(hwnd,chromeProc,id);}
        return DefSubclassProc(hwnd,msg,wp,lp);
    }
    // Auxiliary windows share the same material, framing and footer as the main panel.
    void pageBackground(HWND hwnd,float w,float h) {
        if(GetPropW(hwnd,L"ParallaxRT.ContentSnapshot")){target_->Clear(D2D1::ColorF(0x000000));return;}
        target_->Clear(D2D1::ColorF(0x0b1018));
        if(embeddedPage(hwnd)||GetPropW(hwnd,L"ParallaxRT.HomePage")) {
            // Match the main window gradient at the fixed content-area origin (16, 62).
            glow(34,118,320,0x00d7e8);glow(w-24,h-22,260,0xf71963);
        } else {glow(70,60,280,0x00d7e8);glow(w-30,h-20,220,0xf71963);}
    }
    void paintUtility(HWND hwnd,bool streaming,HDC supplied=nullptr) {
        PAINTSTRUCT ps{};HDC dc=supplied?supplied:BeginPaint(hwnd,&ps);RECT r{};GetClientRect(hwnd,&r);
        HDC memory=CreateCompatibleDC(dc);HBITMAP bitmap=memory?CreateCompatibleBitmap(dc,(std::max)(1L,r.right),(std::max)(1L,r.bottom)):nullptr;
        HGDIOBJ old=bitmap?SelectObject(memory,bitmap):nullptr;HDC drawing=bitmap?memory:dc;
        if(begin(drawing,r)) {
            float w=r.right/scale_,h=r.bottom/scale_;
            pageBackground(hwnd,w,h);
            if(!embeddedPage(hwnd))chrome(w);card(12,embeddedPage(hwnd)?10.f:54.f,w-24,h-(embeddedPage(hwnd)?76.f:120.f));if(!GetPropW(hwnd,L"ParallaxRT.ContentSnapshot"))box(1,h-58,w-2,57,0x0b1018);box(12,h-58,w-24,1,0x2b4356);
            box(24,embeddedPage(hwnd)?11.f:55.f,streaming?110.f:80.f,2,streaming?0x00d7e8:0xf71963,1);
            end();
        }
        if(bitmap){BitBlt(dc,0,0,r.right,r.bottom,memory,0,0,SRCCOPY);SelectObject(memory,old);DeleteObject(bitmap);}if(memory)DeleteDC(memory);
        if(!supplied)EndPaint(hwnd,&ps);
    }
    void styleTooltip(HWND hwnd) {
        if(!hwnd)return;
        SetWindowLongPtrW(hwnd,GWL_STYLE,GetWindowLongPtrW(hwnd,GWL_STYLE)&~TTS_BALLOON);
        SetWindowTheme(hwnd,L"",L"");
        SendMessageW(hwnd,WM_SETFONT,reinterpret_cast<WPARAM>(font_),FALSE);
        SendMessageW(hwnd,TTM_SETTIPBKCOLOR,RGB(16,25,37),0);
        SendMessageW(hwnd,TTM_SETTIPTEXTCOLOR,RGB(222,235,247),0);
        RECT margin{px(14),px(10),px(14),px(10)};SendMessageW(hwnd,TTM_SETMARGIN,0,reinterpret_cast<LPARAM>(&margin));
        SendMessageW(hwnd,TTM_SETDELAYTIME,TTDT_INITIAL,500);
        SendMessageW(hwnd,TTM_ACTIVATE,FALSE,0);
        SetWindowSubclass(hwnd,tooltipProc,1,reinterpret_cast<DWORD_PTR>(this));
    }
    void completeTips(HWND parent,HWND tooltip) {
        struct Context{SettingsTheme* theme;HWND parent,tooltip;} context{this,parent,tooltip};
        EnumChildWindows(parent,[](HWND child,LPARAM data)->BOOL {
            auto& c=*reinterpret_cast<Context*>(data);if(GetParent(child)!=c.parent)return TRUE;
            wchar_t cls[64]{};GetClassNameW(child,cls,64);
            if(wcscmp(cls,L"Button")&&wcscmp(cls,L"Edit")&&wcscmp(cls,WC_COMBOBOXW))return TRUE;
            TOOLINFOW info{sizeof(info)};info.hwnd=c.parent;info.uId=reinterpret_cast<UINT_PTR>(child);
            if(c.theme->tips_.find(child)!=c.theme->tips_.end())return TRUE;
            if(SendMessageW(c.tooltip,TTM_GETTOOLINFOW,0,reinterpret_cast<LPARAM>(&info)))return TRUE;
            wchar_t title[512]{};GetWindowTextW(child,title,512);std::wstring description=title;
            switch(GetDlgCtrlID(child)) {
                case 0x6f00:description=parallaxrt::uiText(L"最小化此窗口。", L"Minimizes this window.");break;
                case 0x6f01:description=parallaxrt::uiText(L"关闭此设置窗口；进行中的任务会按当前功能的关闭规则处理。", L"Closes this settings window. Running tasks follow the close behavior of the current feature.");break;
                case 10:description=parallaxrt::uiText(L"选择要逐帧转换的本地视频文件，原文件不会修改。", L"Select a local video for frame-by-frame conversion. The source is not modified.");break;
                case 11:description=parallaxrt::uiText(L"读取 PotPlayer 当前本地视频作为导出源文件。", L"Uses the local video currently playing in PotPlayer as the export source.");break;
                case 12:description=parallaxrt::uiText(L"选择新 MP4 文件的保存位置，不覆盖已有文件。", L"Choose a new MP4 output file. Existing files are not overwritten.");break;
                case 13:description=wcscmp(cls,L"Edit")==0?parallaxrt::uiText(L"查看当前路径。", L"Shows the current path."):parallaxrt::uiText(L"选择文件或复制当前串流地址。", L"Select a file or copy the current stream URL.");break;
                case 14:description=parallaxrt::uiText(L"自动下载、校验并安装导出所需的 FFmpeg 环境。", L"Downloads, verifies and installs FFmpeg for export automatically.");break;
            }
            if(description.empty())return TRUE;
            auto& stored=c.theme->tipTexts_[child];stored=description;info.uFlags=TTF_IDISHWND|TTF_SUBCLASS;info.lpszText=stored.data();
            SendMessageW(c.tooltip,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&info));return TRUE;
        },reinterpret_cast<LPARAM>(&context));
    }
    static LRESULT CALLBACK tooltipProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        auto* theme=reinterpret_cast<SettingsTheme*>(data);
        if(msg==TTM_ADDTOOLW&&lp) {
            TOOLINFOW tool=*reinterpret_cast<TOOLINFOW*>(lp);
            tool.cbSize=TTTOOLINFOW_V2_SIZE;
            HWND control=(tool.uFlags&TTF_IDISHWND)?reinterpret_cast<HWND>(tool.uId):nullptr;
            if(control&&tool.lpszText&&tool.lpszText!=LPSTR_TEXTCALLBACKW&&
                SetWindowSubclass(control,tipRelayProc,0x7a12,reinterpret_cast<DWORD_PTR>(theme))) {
                theme->tips_[control]={hwnd,tool.lpszText};
                tool.uFlags&=~TTF_SUBCLASS;
                wchar_t cls[32]{};GetClassNameW(control,cls,32);
                if(wcscmp(cls,L"Static")==0)SetWindowLongPtrW(control,GWL_STYLE,GetWindowLongPtrW(control,GWL_STYLE)|SS_NOTIFY);
            }
            return DefSubclassProc(hwnd,msg,wp,reinterpret_cast<LPARAM>(&tool));
        }
        if(msg==WM_ERASEBKGND)return 1;
        if(msg==WM_PAINT){theme->paintHint(hwnd);return 0;}
        if(msg==WM_NCDESTROY) {
            for(auto it=theme->tips_.begin();it!=theme->tips_.end();) {
                if(it->second.owner!=hwnd){++it;continue;}
                if(theme->hoverTip_==it->first)theme->hideHint();
                RemoveWindowSubclass(it->first,tipRelayProc,0x7a12);it=theme->tips_.erase(it);
            }
            RemoveWindowSubclass(hwnd,tooltipProc,id);
        }
        return DefSubclassProc(hwnd,msg,wp,lp);
    }
    void paintHint(HWND hwnd) {
        auto* theme=this;
            PAINTSTRUCT ps{};HDC dc=BeginPaint(hwnd,&ps);RECT r{};GetClientRect(hwnd,&r);
            HDC memory=CreateCompatibleDC(dc);HBITMAP bitmap=memory?CreateCompatibleBitmap(dc,(std::max)(1L,r.right),(std::max)(1L,r.bottom)):nullptr;
            HGDIOBJ old=bitmap?SelectObject(memory,bitmap):nullptr;HDC draw=bitmap?memory:dc;
            FillRect(draw,&r,theme->background_);
            HPEN pen=CreatePen(PS_SOLID,1,RGB(49,113,133));HGDIOBJ oldPen=SelectObject(draw,pen),oldBrush=SelectObject(draw,GetStockObject(NULL_BRUSH));
            RoundRect(draw,0,0,r.right,r.bottom,theme->px(10),theme->px(10));SelectObject(draw,oldPen);SelectObject(draw,oldBrush);DeleteObject(pen);
            for(int x=theme->px(12);x<r.right-theme->px(12);x+=4){UINT32 color=blend(0x00d7e8,0xf71963,float(x)/float((std::max)(1L,r.right)));SetDCBrushColor(draw,RGB((color>>16)&255,(color>>8)&255,color&255));RECT accent{x,0,(std::min)(LONG(x+4),r.right-theme->px(12)),theme->px(2)};FillRect(draw,&accent,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));}
            wchar_t value[4096]{};GetWindowTextW(hwnd,value,4096);InflateRect(&r,-theme->px(14),-theme->px(10));
            HGDIOBJ oldFont=SelectObject(draw,theme->font_);SetBkMode(draw,TRANSPARENT);SetTextColor(draw,RGB(222,235,247));
            DrawTextW(draw,value,-1,&r,DT_WORDBREAK|DT_NOPREFIX);SelectObject(draw,oldFont);
            if(bitmap){RECT full{};GetClientRect(hwnd,&full);BitBlt(dc,0,0,full.right,full.bottom,memory,0,0,SRCCOPY);SelectObject(memory,old);DeleteObject(bitmap);}if(memory)DeleteDC(memory);
            EndPaint(hwnd,&ps);
        }
    void hideHint() {
        if(hoverTip_)KillTimer(hoverTip_,TipTimer);
        hoverTip_=nullptr;
        if(hint_){KillTimer(hint_,TipExpiry);ShowWindow(hint_,SW_HIDE);}
    }
    void trackHint(HWND control) {
        if(tips_.find(control)==tips_.end())return;
        POINT point{};GetCursorPos(&point);
        TRACKMOUSEEVENT tracking{sizeof(tracking),TME_LEAVE,control,0};TrackMouseEvent(&tracking);
        if(hoverTip_!=control){hideHint();hoverTip_=control;hintPoint_=point;SetTimer(control,TipTimer,500,nullptr);}
        else if((!hint_||!IsWindowVisible(hint_))&&(std::abs(point.x-hintPoint_.x)>4||std::abs(point.y-hintPoint_.y)>4)) {
            hintPoint_=point;SetTimer(control,TipTimer,500,nullptr);
        }
    }
    void showHint(HWND control) {
        KillTimer(control,TipTimer);
        auto found=tips_.find(control);POINT point{};GetCursorPos(&point);RECT controlRect{};GetWindowRect(control,&controlRect);
        if(hoverTip_!=control||found==tips_.end()||!IsWindowVisible(control)||!PtInRect(&controlRect,point)){hideHint();return;}
        HWND owner=GetAncestor(control,GA_ROOT);
        if(!hint_) {
            WNDCLASSW wc{};wc.lpfnWndProc=hintProc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"ParallaxRT.TooltipCard";RegisterClassW(&wc);
            hint_=CreateWindowExW(WS_EX_TOPMOST|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,wc.lpszClassName,L"",WS_POPUP,0,0,0,0,owner,nullptr,wc.hInstance,this);
        }
        if(!hint_)return;
        SetWindowLongPtrW(hint_,GWLP_HWNDPARENT,reinterpret_cast<LONG_PTR>(owner));
        const auto description=uiTranslateExact(found->second.text);
        RECT textRect{0,0,px(392),0};HDC dc=GetDC(control);HGDIOBJ old=SelectObject(dc,font_);
        DrawTextW(dc,description.c_str(),-1,&textRect,DT_CALCRECT|DT_WORDBREAK|DT_NOPREFIX);SelectObject(dc,old);ReleaseDC(control,dc);
        int width=(std::max)(px(100),int(textRect.right)+px(28)),height=int(textRect.bottom)+px(20);
        MONITORINFO monitor{sizeof(monitor)};GetMonitorInfoW(MonitorFromWindow(control,MONITOR_DEFAULTTONEAREST),&monitor);
        int left=(std::clamp)(point.x+px(12),monitor.rcWork.left+px(6),(std::max)(monitor.rcWork.left+px(6),monitor.rcWork.right-width-px(6)));
        int top=point.y+px(22);if(top+height>monitor.rcWork.bottom-px(6))top=point.y-height-px(12);
        top=(std::max)(int(monitor.rcWork.top)+px(6),top);
        SetWindowTextW(hint_,description.c_str());
        HRGN rounded=CreateRoundRectRgn(0,0,width+1,height+1,px(10),px(10));if(rounded&&!SetWindowRgn(hint_,rounded,FALSE))DeleteObject(rounded);
        SetWindowPos(hint_,HWND_TOPMOST,left,top,width,height,SWP_NOACTIVATE|SWP_SHOWWINDOW);InvalidateRect(hint_,nullptr,FALSE);
        SetTimer(hint_,TipExpiry,15000,nullptr);
    }
    static LRESULT CALLBACK hintProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
        if(msg==WM_NCCREATE)SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* theme=reinterpret_cast<SettingsTheme*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if(theme&&msg==WM_NCDESTROY&&theme->hint_==hwnd) {
            theme->hint_=nullptr;
            if(theme->hoverTip_)KillTimer(theme->hoverTip_,TipTimer);
            theme->hoverTip_=nullptr;
        }
        if(msg==WM_NCHITTEST)return HTTRANSPARENT;
        if(msg==WM_MOUSEACTIVATE)return MA_NOACTIVATE;
        if(msg==WM_ERASEBKGND)return 1;
        if(theme&&msg==WM_PAINT){theme->paintHint(hwnd);return 0;}
        if(theme&&msg==WM_TIMER&&wp==TipExpiry){theme->hideHint();return 0;}
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
    static LRESULT CALLBACK tipRelayProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        auto* theme=reinterpret_cast<SettingsTheme*>(data);
        if(msg==WM_TIMER&&wp==TipTimer){theme->showHint(hwnd);return 0;}
        if(msg==WM_NCDESTROY){if(theme->hoverTip_==hwnd)theme->hideHint();theme->tips_.erase(hwnd);RemoveWindowSubclass(hwnd,tipRelayProc,id);}
        LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);
        if(msg==WM_MOUSEMOVE)theme->trackHint(hwnd);
        if((msg==WM_MOUSELEAVE||msg==WM_LBUTTONDOWN||msg==WM_RBUTTONDOWN||msg==WM_KILLFOCUS||msg==WM_CANCELMODE)&&theme->hoverTip_==hwnd)theme->hideHint();
        return result;
    }
    void drawHomeBody(float width,float height,bool chinese) {
                const float column=(width-48)/2,right=32+column,cardHeight=height-120;
                card(16,62,column,cardHeight);card(right,62,column,cardHeight);
                icon(8,36,76,24);text(chinese?parallaxrt::uiText(L"AI 推理引擎", L"AI inference engine"):L"AI inference engine",70,74,column-70,28,15,0xe8f5ff,true);
                icon(9,right+20,76,24);text(chinese?parallaxrt::uiText(L"立体视觉与画面", L"Stereo vision & image"):L"Stereo vision & image",right+54,74,column-74,28,15,0xe8f5ff,true);
                box(36,296,column-40,1,0x2b4356);
                text(chinese?parallaxrt::uiText(L"硬件同步", L"Hardware synchronization"):L"Hardware synchronization",36,302,column-40,26,14,0xe8f5ff,true);
    }
    void paintHome(HWND hwnd,bool chinese,HDC supplied=nullptr) {
        PAINTSTRUCT ps{};HDC dc=supplied?supplied:BeginPaint(hwnd,&ps);RECT r{};GetClientRect(hwnd,&r);
        if(begin(dc,r)){pageBackground(hwnd,r.right/scale_,r.bottom/scale_);target_->SetTransform(D2D1::Matrix3x2F::Translation(-16,-62)*D2D1::Matrix3x2F::Scale(scale_,scale_));drawHomeBody(r.right/scale_+32,r.bottom/scale_+120,chinese);end();}
        if(!supplied)EndPaint(hwnd,&ps);
    }
    void paintWindow(HWND hwnd, bool advanced, bool chinese, HDC supplied = nullptr) {
        PAINTSTRUCT ps{}; HDC dc = supplied ? supplied : BeginPaint(hwnd,&ps); RECT rc{}; GetClientRect(hwnd,&rc);
        HDC buffer=CreateCompatibleDC(dc);
        HBITMAP bitmap=buffer ? CreateCompatibleBitmap(dc,(std::max)(1L,rc.right),(std::max)(1L,rc.bottom)) : nullptr;
        HGDIOBJ previous=bitmap ? SelectObject(buffer,bitmap) : nullptr;
        HDC drawing=bitmap ? buffer : dc;
        if (begin(drawing,rc)) {
            const float width=rc.right/scale_, height=rc.bottom/scale_;
            if(advanced&&embeddedPage(hwnd))pageBackground(hwnd,width,height);
            else {target_->Clear(D2D1::ColorF(0x0b1018));glow(50,180,320,0x00d7e8);glow(width-40,height-40,260,0xf71963);
            box(.5f,.5f,width-1,height-1,GetActiveWindow()==hwnd?0x304b5e:0x1e303e,12,true);}
            if (!advanced) {
                box(1,1,width-2,47,0x0b121c,11);box(16,47,width-32,1,0x263b4b);
                text(L"ParallaxRT",26,4,168,38,23,0x00d7e8,true,true);
                text(L"ParallaxRT",29,4,168,38,23,0xf71963,true,true);
                text(L"ParallaxRT",27,4,168,38,23,0xffffff,true,true);
                text(L"REAL-TIME 3D SUITE",200,8,136,30,13,0x8298af);
                text(PARALLAXRT_VERSION_TEXT,342,8,100,30,13,0x9db5ca);
                if(!GetPropW(hwnd,L"ParallaxRT.PageDeck"))drawHomeBody(width,height,chinese);
                box(1,height-58,width-2,57,0x0b1018);
            } else {
                if(!embeddedPage(hwnd))chrome(width);
                target_->SetTransform(D2D1::Matrix3x2F::Translation(float(embeddedPage(hwnd)?embeddedOffset(hwnd):0),embeddedPage(hwnd)?0.f:44.f)*D2D1::Matrix3x2F::Scale(scale_,scale_));
                card(16,12,416,324);card(448,12,416,324);
                text(chinese?parallaxrt::uiText(L"高级设置", L"Advanced settings"):L"Advanced settings",36,22,376,28,16,0xe8f5ff,true);
                text(chinese?parallaxrt::uiText(L"模型与加速环境下载", L"Models & acceleration downloads"):L"Models & acceleration downloads",468,22,376,28,16,0xe8f5ff,true);
            }
            end();
        } else FillRect(drawing,&rc,background_);
        if(bitmap) {
            BitBlt(dc,0,0,rc.right,rc.bottom,buffer,0,0,SRCCOPY);
            SelectObject(buffer,previous); DeleteObject(bitmap);
        }
        if(buffer) DeleteDC(buffer);
        if (!supplied) EndPaint(hwnd,&ps);
    }
    void attach(HWND hwnd,Kind kind) {
        if(!hwnd)return;
        SetWindowSubclass(hwnd,controlProc,static_cast<UINT_PTR>(kind),reinterpret_cast<DWORD_PTR>(this));
        if(kind==Progress) {
            SetWindowLongPtrW(hwnd,GWL_EXSTYLE,GetWindowLongPtrW(hwnd,GWL_EXSTYLE)&~(WS_EX_CLIENTEDGE|WS_EX_STATICEDGE));
            SetWindowLongPtrW(hwnd,GWL_STYLE,GetWindowLongPtrW(hwnd,GWL_STYLE)&~WS_BORDER);
            SetWindowPos(hwnd,nullptr,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
        }
        if(kind==Edit) {
            SetWindowLongPtrW(hwnd,GWL_EXSTYLE,GetWindowLongPtrW(hwnd,GWL_EXSTYLE)&~WS_EX_CLIENTEDGE);
            SetWindowLongPtrW(hwnd,GWL_STYLE,GetWindowLongPtrW(hwnd,GWL_STYLE)|WS_BORDER);
            SendMessageW(hwnd,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELPARAM(px(10),px(10)));
            SetWindowPos(hwnd,nullptr,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
            RECT r{};GetWindowRect(hwnd,&r);HRGN rounded=CreateRoundRectRgn(0,0,r.right-r.left+1,r.bottom-r.top+1,px(12),px(12));
            if(rounded&&!SetWindowRgn(hwnd,rounded,FALSE))DeleteObject(rounded);
        }
        if (kind != Label && kind != Progress && kind != Badge && kind != Status)
            SetWindowLongPtrW(hwnd,GWL_STYLE,GetWindowLongPtrW(hwnd,GWL_STYLE)|WS_TABSTOP);
        if(reinterpret_cast<HFONT>(SendMessageW(hwnd,WM_GETFONT,0,0))!=font_)
            SendMessageW(hwnd,WM_SETFONT,reinterpret_cast<WPARAM>(font_),FALSE);
        if(kind==Badge || kind==Status) {
            RECT r{}; GetClientRect(hwnd,&r);
            HRGN rounded=CreateRoundRectRgn(0,0,r.right+1,r.bottom+1,px(16),px(16));
            if(rounded && !SetWindowRgn(hwnd,rounded,FALSE)) DeleteObject(rounded);
        }
        if (kind == Combo || kind==Presets) {
            if(SendMessageW(hwnd,CB_GETITEMHEIGHT,0,0)!=px(28))
                SendMessageW(hwnd,CB_SETITEMHEIGHT,0,px(28));
            if(SendMessageW(hwnd,CB_GETITEMHEIGHT,static_cast<WPARAM>(-1),0)!=px(32))
                SendMessageW(hwnd,CB_SETITEMHEIGHT,static_cast<WPARAM>(-1),px(32));
        }
        SetWindowSubclass(hwnd,controlProc,static_cast<UINT_PTR>(kind),reinterpret_cast<DWORD_PTR>(this));
        if(kind==Combo) {
            COMBOBOXINFO info{sizeof(info)};
            if(GetComboBoxInfo(hwnd,&info)) {
                SetWindowTheme(info.hwndList,L"",L"");
                SetWindowSubclass(info.hwndList,dropdownProc,2,reinterpret_cast<DWORD_PTR>(this));
                SetPropW(info.hwndList,L"ParallaxRT.Combo",hwnd);
            }
        }
        if(kind==Combo && GetDlgCtrlID(hwnd)==3002) {
            COMBOBOXINFO info{sizeof(COMBOBOXINFO)};
            if(GetComboBoxInfo(hwnd,&info)) SetWindowSubclass(info.hwndList,modelListProc,1,reinterpret_cast<DWORD_PTR>(hwnd));
        }
    }
    static LRESULT CALLBACK dropdownProc(HWND list,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        auto* theme=reinterpret_cast<SettingsTheme*>(data);
        if(msg==WM_ERASEBKGND)return 1;
        if(msg==WM_PAINT) {
            PAINTSTRUCT ps{};HDC dc=BeginPaint(list,&ps);RECT r{};GetClientRect(list,&r);
            HDC memory=CreateCompatibleDC(dc);HBITMAP bitmap=memory?CreateCompatibleBitmap(dc,(std::max)(1L,r.right),(std::max)(1L,r.bottom)):nullptr;HGDIOBJ old=bitmap?SelectObject(memory,bitmap):nullptr;HDC drawing=bitmap?memory:dc;
            HWND combo=static_cast<HWND>(GetPropW(list,L"ParallaxRT.Combo"));
            if(theme->begin(drawing,r)) {
                theme->target_->Clear(D2D1::ColorF(0x101925));
                int count=int(SendMessageW(list,LB_GETCOUNT,0,0)),top=int(SendMessageW(list,LB_GETTOPINDEX,0,0));
                int selected=int(SendMessageW(list,LB_GETCURSEL,0,0));
                for(int i=(std::max)(0,top);i<count;++i) {
                    RECT item{};if(SendMessageW(list,LB_GETITEMRECT,i,reinterpret_cast<LPARAM>(&item))==LB_ERR || item.top>=r.bottom)break;
                    wchar_t value[1024]{};auto length=SendMessageW(combo,CB_GETLBTEXTLEN,i,0);
                    if(length>=0&&length<1024)SendMessageW(combo,CB_GETLBTEXT,i,reinterpret_cast<LPARAM>(value));
                    bool available=GetDlgCtrlID(combo)!=3002||modelItemEnabled(combo,i);
                    float y=item.top/theme->scale_,h=(item.bottom-item.top)/theme->scale_,w=r.right/theme->scale_;
                    if(i==selected&&available){theme->box(3,y+1,w-6,h-2,0x153a48,6);theme->box(3,y+1,2,h-2,0x00d7e8,1);}
                    theme->text(value,12,y,w-24,h,12,available?(i==selected?0xe9fcff:0xb6c9dc):0x64748b);
                }
                theme->end();
            }
            if(bitmap){BitBlt(dc,0,0,r.right,r.bottom,memory,0,0,SRCCOPY);SelectObject(memory,old);DeleteObject(bitmap);}if(memory)DeleteDC(memory);
            EndPaint(list,&ps);return 0;
        }
        if(msg==WM_NCDESTROY){RemovePropW(list,L"ParallaxRT.Combo");RemoveWindowSubclass(list,dropdownProc,id);}
        const bool changesSelection=msg==WM_MOUSEMOVE||msg==WM_KEYDOWN||msg==WM_MOUSEWHEEL||msg==LB_SETCURSEL||msg==LB_SETTOPINDEX;
        const LRESULT selection=changesSelection?SendMessageW(list,LB_GETCURSEL,0,0):0,top=changesSelection?SendMessageW(list,LB_GETTOPINDEX,0,0):0;
        // Native list selection draws directly to its DC before WM_PAINT. Freeze that
        // pass so only our buffered themed paint reaches the screen.
        if(changesSelection)SendMessageW(list,WM_SETREDRAW,FALSE,0);
        LRESULT result=DefSubclassProc(list,msg,wp,lp);
        if(changesSelection&&IsWindow(list)){
            SendMessageW(list,WM_SETREDRAW,TRUE,0);
            RedrawWindow(list,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);
        }
        if((msg==WM_SHOWWINDOW&&wp)||(msg==WM_WINDOWPOSCHANGED&&(reinterpret_cast<WINDOWPOS*>(lp)->flags&SWP_SHOWWINDOW)))
            RedrawWindow(list,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);
        if(changesSelection&&IsWindow(list)&&(selection!=SendMessageW(list,LB_GETCURSEL,0,0)||top!=SendMessageW(list,LB_GETTOPINDEX,0,0)))InvalidateRect(list,nullptr,FALSE);
        if(IsWindow(list)&&(msg==WM_LBUTTONUP||msg==WM_KEYUP||msg==WM_SHOWWINDOW||msg==WM_CAPTURECHANGED||msg==LB_SETCURSEL)){
            HWND combo=static_cast<HWND>(GetPropW(list,L"ParallaxRT.Combo"));
            if(IsWindow(combo))PostMessageW(combo,WM_APP+377,0,0);
        }
        return result;
    }
    void updateSegmentPosition() {
        if(!segmentStarted_) return;
        float elapsed=(std::min)(1.f,(GetTickCount64()-segmentStarted_)/180.f);
        float ease=elapsed*elapsed*(3-2*elapsed);
        segmentPosition_=segmentFrom_+(segmentTarget_-segmentFrom_)*ease;
        if(elapsed>=1) segmentStarted_=0;
    }
    static int segmentCount(HWND hwnd) {
        wchar_t labels[1024]{}; GetWindowTextW(hwnd,labels,1024);
        int count=1; for(const auto ch:labels) if(ch==L'|') ++count; return count;
    }
    void setSegment(HWND hwnd,int index,bool animate) {
        index=(std::clamp)(index,0,segmentCount(hwnd)-1);
        updateSegmentPosition();
        segmentSelection_=index; segmentFrom_=segmentPosition_; segmentTarget_=static_cast<float>(index);
        BOOL animations=TRUE; SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&animations,0);
        if(animate && animations && segmentFrom_!=segmentTarget_) {
            segmentStarted_=GetTickCount64(); SetTimer(hwnd,19,16,nullptr);
        } else { segmentPosition_=segmentTarget_; segmentStarted_=0; KillTimer(hwnd,19); }
        InvalidateRect(hwnd,nullptr,FALSE);
    }
    void chooseSegment(HWND hwnd,int index) {
        HWND combo=GetDlgItem(GetParent(hwnd),3001);
        index=(std::clamp)(index,0,segmentCount(hwnd)-1);
        if(index==segmentSelection_) return;
        SendMessageW(combo,CB_SETCURSEL,index,0);
        setSegment(hwnd,index,true);
        SendMessageW(GetParent(hwnd),WM_COMMAND,MAKEWPARAM(3001,CBN_SELCHANGE),reinterpret_cast<LPARAM>(combo));
    }
    void drawModelItem(const DRAWITEMSTRUCT& item) {
        if(!begin(item.hDC,item.rcItem)) return;
        const float w=(item.rcItem.right-item.rcItem.left)/scale_;
        const float h=(item.rcItem.bottom-item.rcItem.top)/scale_;
        const bool available=item.itemID!=static_cast<UINT>(-1) && item.itemData==1;
        target_->Clear(D2D1::ColorF(available && (item.itemState & ODS_SELECTED) ? 0x253e47 : 0x181d26));
        wchar_t value[512]{};
        if(item.itemID!=static_cast<UINT>(-1)) {
            const LRESULT length=SendMessageW(item.hwndItem,CB_GETLBTEXTLEN,item.itemID,0);
            if(length>=0 && length<512) SendMessageW(item.hwndItem,CB_GETLBTEXT,item.itemID,reinterpret_cast<LPARAM>(value));
        }
        text(value,10,0,w-20,h,12,available ? 0xe2e8f0 : 0x64748b);
        if(available && (item.itemState & ODS_FOCUS)) box(1,1,w-2,h-2,0x00dce9,3,true);
        end();
    }
    static bool modelItemEnabled(HWND combo,int index) {
        return index>=0 && SendMessageW(combo,CB_GETITEMDATA,index,0)==1;
    }
    static void moveModelSelection(HWND combo,int direction,bool edge=false) {
        int count=static_cast<int>(SendMessageW(combo,CB_GETCOUNT,0,0));
        int old=static_cast<int>(SendMessageW(combo,CB_GETCURSEL,0,0));
        int start=edge ? (direction>0 ? 0 : count-1) : old+direction;
        if(old<0 && !edge) start=direction>0 ? 0 : count-1;
        for(int i=start;i>=0 && i<count;i+=direction) {
            if(!modelItemEnabled(combo,i)) continue;
            SendMessageW(combo,CB_SETCURSEL,i,0);
            if(i!=old) SendMessageW(GetParent(combo),WM_COMMAND,
                MAKEWPARAM(GetDlgCtrlID(combo),CBN_SELCHANGE),reinterpret_cast<LPARAM>(combo));
            break;
        }
    }
    static LRESULT CALLBACK modelListProc(HWND list,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        HWND combo=reinterpret_cast<HWND>(data);
        if(msg==LB_SETCURSEL && static_cast<int>(wp)>=0 && !modelItemEnabled(combo,static_cast<int>(wp))) return LB_ERR;
        if(msg==WM_LBUTTONDOWN || msg==WM_LBUTTONUP || msg==WM_LBUTTONDBLCLK || msg==WM_MOUSEMOVE) {
            LRESULT hit=SendMessageW(list,LB_ITEMFROMPOINT,0,lp);
            if(HIWORD(hit)==0 && !modelItemEnabled(combo,LOWORD(hit))) return 0;
        }
        const bool navigation=msg==WM_KEYDOWN && !(GetKeyState(VK_MENU)&0x8000) &&
            (wp==VK_UP || wp==VK_DOWN || wp==VK_HOME || wp==VK_END || wp==VK_PRIOR || wp==VK_NEXT);
        if(navigation || (msg==WM_CHAR && wp>=32) || msg==WM_MOUSEWHEEL) return SendMessageW(combo,msg,wp,lp);
        LRESULT result=DefSubclassProc(list,msg,wp,lp);
        if(msg==WM_NCDESTROY) RemoveWindowSubclass(list,modelListProc,id);
        return result;
    }
    void paintControl(HWND hwnd,Kind kind,HDC supplied = nullptr) {
        PAINTSTRUCT ps{}; HDC dc=supplied ? supplied : BeginPaint(hwnd,&ps); RECT rc{}; GetClientRect(hwnd,&rc);
        // Draw a complete frame offscreen. Native text/progress updates cannot expose a white intermediate frame.
        HDC buffer=CreateCompatibleDC(dc);
        HBITMAP bitmap=CreateCompatibleBitmap(dc,(std::max)(1L,rc.right),(std::max)(1L,rc.bottom));
        HGDIOBJ previous=bitmap ? SelectObject(buffer,bitmap) : nullptr;
        HDC drawing=bitmap && buffer ? buffer : dc;
        if (begin(drawing,rc)) {
            float w=(rc.right-rc.left)/scale_, h=(rc.bottom-rc.top)/scale_;
            controlBackdrop(hwnd);
            wchar_t value[1024]{}; GetWindowTextW(hwnd,value,1024);
            bool enabled=IsWindowEnabled(hwnd)!=FALSE;
            const auto found=interactions_.find(hwnd);
            const float hover=enabled&&found!=interactions_.end()?found->second.light:0;
            const bool pressed=enabled&&found!=interactions_.end()&&found->second.pressed;
            if(pressed && kind==Button)target_->SetTransform(D2D1::Matrix3x2F::Scale(.985f,.96f,D2D1::Point2F(w/2,h/2))*D2D1::Matrix3x2F::Scale(scale_,scale_));
            UINT32 fg=enabled ? 0xe2e8f0 : 0x64748b;
            if (kind==Label) {
                const bool heading=GetPropW(hwnd,L"ParallaxRT.Heading")!=nullptr,numeric=GetPropW(hwnd,L"ParallaxRT.Numeric")!=nullptr;
                if(numeric){box(1,1,w-2,h-2,0x0d1b28,5);box(1,1,w-2,h-2,0x304b5e,5,true);}
                bool pictogram=heading&&(value[0]==L'▣'||value[0]==L'◉');if(pictogram)icon(value[0]==L'▣'?1:2,0,(h-22)/2,22,value[0]==L'▣'?0xf71963:0x00d7e8);
                text(pictogram?value+2:value,pictogram?34.f:numeric?5.f:0.f,0,w-(pictogram?34.f:numeric?10.f:0.f),h,heading?16.f:GetPropW(hwnd,L"ParallaxRT.CompactStatus")?11.f:12.f,heading?0xe8f5ff:numeric?0xcdeafa:GetPropW(hwnd,L"ParallaxRT.CyanText")?0x00d7e8:0x9db5ca,heading,false,numeric,h>32);
            }
            if(kind==Badge || kind==Status) {
                box(1,1,w-2,h-2,kind==Badge ? 0x0c2c32 : 0x101925,8);
                box(1,1,w-2,h-2,kind==Badge ? 0x12606a : 0x2b4356,8,true);
                const bool live=GetPropW(hwnd,L"ParallaxRT.Active")!=nullptr;
                box(11,h/2-4,8,8,live ? (kind==Badge ? 0x00f2fe : 0x22c55e) : 0x64748b,4);
                text(value,27,0,w-34,h,kind==Status ? 11.f : 12.f,kind==Badge ? 0x00f2fe : 0x94a3b8,kind==Badge);
            }
            if(kind==Segments) {
                updateSegmentPosition();
                box(0,0,w,h,0x0c1722,9);box(.5f,.5f,w-1,h-1,blend(0x2b4356,0x00d7e8,hover*.6f),9,true);
                const int count=segmentCount(hwnd);
                const float slot=(w-4)/count;
                gradient(2+slot*segmentPosition_,2,slot,h-4,6);
                std::wstring labels=value;
                size_t start=0;
                for(int i=0;i<count;++i) {
                    size_t end=labels.find(L'|',start);
                    text(labels.substr(start,end==std::wstring::npos ? end : end-start),
                        2+i*slot,0,slot,h,12,i==segmentSelection_ ? 0xffffff : 0x94a3b8,
                        i==segmentSelection_,false,true);
                    start=end==std::wstring::npos ? labels.size() : end+1;
                }
            }
            if(kind==Presets) {
                int selected=int(SendMessageW(hwnd,CB_GETCURSEL,0,0));
                auto& motion=interactions_[hwnd];float position=motion.slotStarted?motion.slot:float((std::max)(0,selected));
                box(1,1,w-2,h-2,0x0c1722,8);box(1,1,w-2,h-2,0x2b4356,8,true);
                float slot=(w-6)/3;
                box(3+slot*position,3,slot,h-6,0x123745,7);
                box(3+slot*position,3,slot,h-6,blend(0x008d9f,0x00d7e8,hover),7,true);
                for(int i=0;i<3;++i){wchar_t label[128]{};auto length=SendMessageW(hwnd,CB_GETLBTEXTLEN,i,0);if(length>=0&&length<128)SendMessageW(hwnd,CB_GETLBTEXT,i,reinterpret_cast<LPARAM>(label));text(label,3+i*slot,0,slot,h,12,i==selected?0xeaffff:0x94a9bf,i==selected,false,true);}
            }
            if (kind==Button || kind==Combo) {
                const int controlId=GetDlgCtrlID(hwnd);
                const bool primary=controlId==3014||GetPropW(hwnd,L"ParallaxRT.Primary");
                if (primary&&enabled) { gradient(1,1,w-2,h-2,8);fg=0x07111b; }
                else { box(1,1,w-2,h-2,blend(pressed?0x09131d:0x121f2d,0x153745,hover*.7f),8); box(1,1,w-2,h-2,blend(0x304b5e,0x00d7e8,hover),8,true); }
                if(hover>.02f&&enabled){glow(w*.5f,h*.5f,(std::min)(w*.5f,80.f),0x00d7e8);box(2,2,w-4,h-4,blend(0x304b5e,0x00d7e8,hover),7,true);}
                if (kind==Combo) {
                    int selected=static_cast<int>(SendMessageW(hwnd,CB_GETCURSEL,0,0));
                    if (selected>=0) {
                        LRESULT length=SendMessageW(hwnd,CB_GETLBTEXTLEN,selected,0);
                        if (length>=0 && length<1024) SendMessageW(hwnd,CB_GETLBTEXT,selected,reinterpret_cast<LPARAM>(value));
                    }
                    if(GetDlgCtrlID(hwnd)==3002 && selected<0) {
                        wcscpy_s(value,L"—"); fg=0x64748b;
                    }
                    text(value,12,0,w-36,h,12,fg); text(L"⌄",w-24,0,20,h,14,0x94a3b8);
                } else {
                    int pictogram=controlId==3033?10:controlId==3030?1:controlId==3032?2:controlId==3020?3:controlId==3016?4:controlId==20?5:controlId==21?6:0;
                    if(pictogram)icon(pictogram,12,(h-18)/2,18,primary?0x07111b:pictogram==1?0xf71963:0x00d7e8);
                    const wchar_t* caption=value;if(value[0]==L'▣'||value[0]==L'◉')caption=value+2;
                    text(caption,pictogram?34.f:12.f,0,w-(pictogram?44.f:24.f),h,12,fg,primary,false,true);
                }
            }
            if (kind==Check) {
                bool checked=SendMessageW(hwnd,BM_GETCHECK,0,0)==BST_CHECKED;
                if ((GetDlgCtrlID(hwnd)==3010||GetDlgCtrlID(hwnd)==3145||GetDlgCtrlID(hwnd)==3146)) {
                    target_->Clear(D2D1::ColorF(0x0b121c));
                    text(value,0,0,w-58,h,12,0x94a3b8);
                    if(checked) gradient(w-44,(h-20)/2,42,20,10);
                    else box(w-44,(h-20)/2,42,20,0x344050,10);
                    box(checked ? w-20 : w-41,(h-14)/2,14,14,0xffffff,7);
                } else {
                    box(1,(h-16)/2,16,16,checked ? 0x00d7e8 : blend(0x162635,0x235063,hover),4);
                    box(1,(h-16)/2,16,16,blend(0x365367,0x00d7e8,checked?1.f:hover),4,true);
                    if (checked) text(L"✓",3,0,14,h,12,0x090b0e,true);
                    text(value,25,0,w-27,h,12,fg);
                }
            }
            if (kind==Slider) {
                RECT channel{},thumb{};
                SendMessageW(hwnd,TBM_GETCHANNELRECT,0,reinterpret_cast<LPARAM>(&channel));
                SendMessageW(hwnd,TBM_GETTHUMBRECT,0,reinterpret_cast<LPARAM>(&thumb));
                float left=channel.left/scale_,right=channel.right/scale_;
                float center=(thumb.left+thumb.right)/2.f/scale_;
                float y=(thumb.top+thumb.bottom)/2.f/scale_;
                box(left,y-3,right-left,6,0x273e50,3);
                gradient(left,y-3,(std::max)(0.f,center-left),6,3);
                if(hover>.1f||pressed)glow(center,y,18,0x00d7e8);
                float radius=7+hover*2+(pressed?1:0);
                box(center-radius,y-radius,2*radius,2*radius,enabled ? 0xd8edff : 0x64748b,radius);
            }
            if (kind==Progress) {
                PBRANGE range{}; SendMessageW(hwnd,PBM_GETRANGE,FALSE,reinterpret_cast<LPARAM>(&range));
                int pos=static_cast<int>(SendMessageW(hwnd,PBM_GETPOS,0,0));
                float fraction=range.iHigh>range.iLow ? (pos-range.iLow)/float(range.iHigh-range.iLow) : 0;
                fraction=(std::clamp)(fraction,0.f,1.f);
                box(0,2,w,h-4,0x23394b,6); if(fraction>0)gradient(0,2,w*fraction,h-4,6);
            }
            if (GetFocus()==hwnd) box(1,1,w-2,h-2,0x00dce9,4,true);
            end();
        } else FillRect(drawing,&rc,background_);
        if(drawing==buffer) BitBlt(dc,0,0,rc.right,rc.bottom,buffer,0,0,SRCCOPY);
        if(previous) SelectObject(buffer,previous);
        if(bitmap) DeleteObject(bitmap);
        if(buffer) DeleteDC(buffer);
        if (!supplied) EndPaint(hwnd,&ps);
    }
    static LRESULT CALLBACK controlProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data) {
        UiLatencyScope latency("control",hwnd,msg,wp);
        auto* theme=reinterpret_cast<SettingsTheme*>(data);
        const Kind kind=static_cast<Kind>(id);
        if(msg==WM_SHOWWINDOW&&!lp&&!GetPropW(hwnd,L"ParallaxRT.NativeRedrawGuard")){if(wp)RemovePropW(hwnd,L"ParallaxRT.RequestedHidden");else SetPropW(hwnd,L"ParallaxRT.RequestedHidden",reinterpret_cast<HANDLE>(1));}
        const bool interactive=kind==Button||kind==Check||kind==Combo||kind==Slider||kind==Segments||kind==Presets||kind==Edit;
        if(msg==WM_NCDESTROY){KillTimer(hwnd,MotionTimer);theme->interactions_.erase(hwnd);theme->tipTexts_.erase(hwnd);}
        if(interactive) {
            if(msg==WM_MOUSEMOVE){TRACKMOUSEEVENT tracking{sizeof(tracking),TME_LEAVE,hwnd,0};TrackMouseEvent(&tracking);theme->animate(hwnd,true,theme->interactions_[hwnd].pressed);}
            if(msg==WM_MOUSELEAVE)theme->animate(hwnd,false,false);
            if(msg==WM_LBUTTONDOWN||msg==WM_LBUTTONDBLCLK)theme->animate(hwnd,true,true);
            if(msg==WM_LBUTTONUP||msg==WM_CAPTURECHANGED||msg==WM_CANCELMODE||msg==WM_KILLFOCUS||msg==WM_ENABLE)
                theme->animate(hwnd,msg==WM_LBUTTONUP||theme->interactions_[hwnd].hot,false);
            if(msg==WM_KEYDOWN&&wp==VK_SPACE)theme->animate(hwnd,true,true);
            if(msg==WM_KEYUP&&wp==VK_SPACE)theme->animate(hwnd,false,false);
            if(msg==WM_TIMER&&wp==MotionTimer) {
                auto& state=theme->interactions_[hwnd];float time=(std::min)(1.f,(GetTickCount64()-state.started)/150.f);
                float eased=1-(1-time)*(1-time)*(1-time);state.light=state.from+(state.goal-state.from)*eased;
                if(state.slotStarted){float t=(std::min)(1.f,(GetTickCount64()-state.slotStarted)/200.f);float ease=1-(1-t)*(1-t)*(1-t);state.slot=state.slotFrom+(state.slotGoal-state.slotFrom)*ease;if(t>=1)state.slotStarted=0;}
                if(time>=1&&!state.slotStarted)KillTimer(hwnd,MotionTimer);
                InvalidateRect(hwnd,nullptr,FALSE);return 0;
            }
        }
        if(kind==Edit) {
            // Keep native text selection, IME, caret, accessibility and clipboard behavior.
            if(msg==WM_NCCALCSIZE) {
                LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);
                RECT& client=wp?reinterpret_cast<NCCALCSIZE_PARAMS*>(lp)->rgrc[0]:*reinterpret_cast<RECT*>(lp);
                const int pad=(std::min)(theme->px(6),int((std::max)(0L,(client.bottom-client.top-theme->px(16))/2)));
                client.top+=pad;client.bottom-=pad;return result;
            }
            if(msg==WM_NCPAINT) {
                HDC dc=GetWindowDC(hwnd);RECT window{},client{};GetWindowRect(hwnd,&window);GetClientRect(hwnd,&client);
                MapWindowPoints(hwnd,nullptr,reinterpret_cast<POINT*>(&client),2);OffsetRect(&client,-window.left,-window.top);
                RECT r{0,0,window.right-window.left,window.bottom-window.top};ExcludeClipRect(dc,client.left,client.top,client.right,client.bottom);
                FillRect(dc,&r,theme->background_);
                HPEN pen=CreatePen(PS_SOLID,1,theme->interactions_[hwnd].hot||GetFocus()==hwnd?RGB(0,215,232):RGB(48,75,94));
                HGDIOBJ oldPen=SelectObject(dc,pen),oldBrush=SelectObject(dc,GetStockObject(NULL_BRUSH));
                RoundRect(dc,0,0,r.right,r.bottom,theme->px(12),theme->px(12));SelectObject(dc,oldPen);SelectObject(dc,oldBrush);DeleteObject(pen);
                ReleaseDC(hwnd,dc);return 0;
            }
            if(msg==WM_SETFOCUS||msg==WM_KILLFOCUS||msg==WM_MOUSEMOVE||msg==WM_MOUSELEAVE)
                RedrawWindow(hwnd,nullptr,nullptr,RDW_FRAME|RDW_INVALIDATE);
            if(msg==WM_NCDESTROY)RemoveWindowSubclass(hwnd,controlProc,id);
            return DefSubclassProc(hwnd,msg,wp,lp);
        }
        if(kind==Progress&&msg==WM_NCPAINT)return 0;
        if(kind==Presets) {
            if(msg==CB_SETCURSEL&&int(wp)!=int(SendMessageW(hwnd,CB_GETCURSEL,0,0))) {
                auto& motion=theme->interactions_[hwnd];int old=int(SendMessageW(hwnd,CB_GETCURSEL,0,0));
                motion.slotFrom=motion.slotStarted?motion.slot:float((std::max)(0,old));motion.slotGoal=float(wp);motion.slot=motion.slotFrom;
                BOOL animations=TRUE;SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&animations,0);
                motion.slotStarted=animations?GetTickCount64():0;SetTimer(hwnd,MotionTimer,16,nullptr);
            }
            if(msg==WM_GETDLGCODE)return DLGC_WANTARROWS;
            if(msg==WM_KEYDOWN&&(wp==VK_LEFT||wp==VK_RIGHT||wp==VK_UP||wp==VK_DOWN||wp==VK_HOME||wp==VK_END||wp==VK_SPACE)) {
                int old=int(SendMessageW(hwnd,CB_GETCURSEL,0,0));
                int index=wp==VK_HOME?0:wp==VK_END?2:wp==VK_SPACE?(old+1)%3:(std::clamp)(old+((wp==VK_RIGHT||wp==VK_DOWN)?1:-1),0,2);
                SendMessageW(hwnd,CB_SETCURSEL,index,0);if(index!=old)SendMessageW(GetParent(hwnd),WM_COMMAND,MAKEWPARAM(GetDlgCtrlID(hwnd),CBN_SELCHANGE),reinterpret_cast<LPARAM>(hwnd));return 0;
            }
            if((msg==WM_SYSKEYDOWN&&wp==VK_DOWN)||(msg==WM_KEYDOWN&&wp==VK_F4))return 0;
            if(msg==WM_CHAR&&wp==VK_SPACE)return 0;
            if(msg==WM_LBUTTONDOWN) {
                SetFocus(hwnd);RECT r{};GetClientRect(hwnd,&r);
                int index=(std::clamp)(int(static_cast<short>(LOWORD(lp))*3/(std::max)(1L,r.right)),0,2);
                if(index!=SendMessageW(hwnd,CB_GETCURSEL,0,0)) {
                    SendMessageW(hwnd,CB_SETCURSEL,index,0);
                    SendMessageW(GetParent(hwnd),WM_COMMAND,MAKEWPARAM(GetDlgCtrlID(hwnd),CBN_SELCHANGE),reinterpret_cast<LPARAM>(hwnd));
                }
                return 0;
            }
            if(msg==WM_LBUTTONUP||msg==WM_LBUTTONDBLCLK||msg==CB_SHOWDROPDOWN)return 0;
        }
        if(static_cast<Kind>(id)==Segments) {
            if(msg==SetSegment) { theme->setSegment(hwnd,static_cast<int>(wp),lp!=0); return 0; }
            if(msg==GetSegment) return theme->segmentSelection_;
            if(msg==WM_GETDLGCODE) return DLGC_WANTARROWS;
            if(msg==WM_LBUTTONDOWN) {
                SetFocus(hwnd); RECT r{}; GetClientRect(hwnd,&r);
                theme->chooseSegment(hwnd,static_cast<short>(LOWORD(lp))*segmentCount(hwnd)/(std::max)(1L,r.right)); return 0;
            }
            if(msg==WM_KEYDOWN && (wp==VK_LEFT || wp==VK_RIGHT || wp==VK_HOME || wp==VK_END)) {
                theme->chooseSegment(hwnd,wp==VK_HOME ? 0 : wp==VK_END ? segmentCount(hwnd)-1 : theme->segmentSelection_+(wp==VK_RIGHT ? 1 : -1)); return 0;
            }
            if(msg==WM_TIMER && wp==19) {
                theme->updateSegmentPosition(); InvalidateRect(hwnd,nullptr,FALSE);
                if(!theme->segmentStarted_) KillTimer(hwnd,19); return 0;
            }
            if(msg==WM_NCDESTROY) KillTimer(hwnd,19);
        }
        if(static_cast<Kind>(id)==Combo && GetDlgCtrlID(hwnd)==3002) {
            if(msg==CB_SETCURSEL && static_cast<int>(wp)>=0 && !modelItemEnabled(hwnd,static_cast<int>(wp))) return CB_ERR;
            if(msg==WM_KEYDOWN && !(GetKeyState(VK_MENU)&0x8000)) {
                if(wp==VK_DOWN || wp==VK_NEXT || wp==VK_UP || wp==VK_PRIOR || wp==VK_HOME || wp==VK_END) {
                    moveModelSelection(hwnd,(wp==VK_UP || wp==VK_PRIOR || wp==VK_END) ? -1 : 1,wp==VK_HOME || wp==VK_END);
                    return 0;
                }
            }
            if(msg==WM_MOUSEWHEEL) {
                moveModelSelection(hwnd,static_cast<short>(HIWORD(wp))>0 ? -1 : 1); return 0;
            }
            // Native type-ahead can choose a disabled row without sending CB_SETCURSEL.
            if(msg==WM_CHAR && wp>=32) {
                int count=static_cast<int>(SendMessageW(hwnd,CB_GETCOUNT,0,0));
                int old=static_cast<int>(SendMessageW(hwnd,CB_GETCURSEL,0,0));
                for(int offset=1;offset<=count;++offset) {
                    int index=(old+offset+count)%count;
                    if(!modelItemEnabled(hwnd,index)) continue;
                    wchar_t value[512]{};
                    LRESULT length=SendMessageW(hwnd,CB_GETLBTEXTLEN,index,0);
                    if(length<0 || length>=512) continue;
                    SendMessageW(hwnd,CB_GETLBTEXT,index,reinterpret_cast<LPARAM>(value));
                    wchar_t typed=static_cast<wchar_t>(wp);
                    if(CompareStringOrdinal(value,1,&typed,1,TRUE)!=CSTR_EQUAL) continue;
                    SendMessageW(hwnd,CB_SETCURSEL,index,0);
                    if(index!=old) SendMessageW(GetParent(hwnd),WM_COMMAND,MAKEWPARAM(3002,CBN_SELCHANGE),reinterpret_cast<LPARAM>(hwnd));
                    break;
                }
                return 0;
            }
        }
        // Polling telemetry must not redraw unchanged labels/progress bars every 250 ms.
        if (msg==WM_SETTEXT && lp) {
            wchar_t previous[1024]{}; GetWindowTextW(hwnd,previous,1024);
            if (wcscmp(previous,reinterpret_cast<const wchar_t*>(lp))==0) return TRUE;
            // Buttons must keep WS_VISIBLE throughout their native input lifecycle.
            if(kind==Button){LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);return result;}
            // STATIC's default WM_SETTEXT draws synchronously outside WM_PAINT.
            // A button click synchronously notifies its parent, which can update
            // this caption while the input handler already owns the redraw guard.
            // WM_SETREDRAW temporarily clears WS_VISIBLE; nested text updates must
            // not mistake that temporary state for an intentional hide.
            const bool outer=!GetPropW(hwnd,L"ParallaxRT.NativeRedrawGuard");
            const bool visible=(GetWindowLongPtrW(hwnd,GWL_STYLE)&WS_VISIBLE)!=0;
            if(outer){SetPropW(hwnd,L"ParallaxRT.NativeRedrawGuard",reinterpret_cast<HANDLE>(1));DefSubclassProc(hwnd,WM_SETREDRAW,FALSE,0);}
            LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);
            if(outer&&IsWindow(hwnd)){
                DefSubclassProc(hwnd,WM_SETREDRAW,TRUE,0);
                if(!visible||GetPropW(hwnd,L"ParallaxRT.RequestedHidden"))ShowWindow(hwnd,SW_HIDE);
                RemovePropW(hwnd,L"ParallaxRT.NativeRedrawGuard");
                InvalidateRect(hwnd,nullptr,FALSE);
            }
            return result;
        }
        if (msg==BM_SETCHECK && static_cast<Kind>(id)==Check &&
            SendMessageW(hwnd,BM_GETCHECK,0,0)==static_cast<LRESULT>(wp)) return 0;
        if (msg==PBM_SETPOS && static_cast<Kind>(id)==Progress &&
            SendMessageW(hwnd,PBM_GETPOS,0,0)==static_cast<LRESULT>(wp)) return wp;
        if(msg==CB_SETCURSEL && (kind==Combo||kind==Presets) && SendMessageW(hwnd,CB_GETCURSEL,0,0)==static_cast<LRESULT>(wp)) return wp;
        if (msg==WM_PAINT) { theme->paintControl(hwnd,static_cast<Kind>(id)); return 0; }
        if(kind==Combo&&msg==WM_APP+377){
            // Native combo selection can paint the closed field directly after
            // its list notifications. Repaint after that native transaction ends.
            RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);
            COMBOBOXINFO info{sizeof(info)};
            if(GetComboBoxInfo(hwnd,&info)&&IsWindowVisible(info.hwndList))RedrawWindow(info.hwndList,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);
            return 0;
        }
        if (msg==WM_PRINTCLIENT) { theme->paintControl(hwnd,static_cast<Kind>(id),reinterpret_cast<HDC>(wp)); return 0; }
        if (msg==WM_ERASEBKGND) return 1;
        // Native controls also draw directly during input, focus and resize messages.
        // Keep their state/notifications, but let our buffered WM_PAINT own all pixels.
        const bool mutation=msg==WM_ENABLE || msg==CB_SETCURSEL || msg==CB_SETITEMHEIGHT || msg==CB_RESETCONTENT || msg==CB_ADDSTRING ||
            msg==PBM_SETPOS || msg==BM_SETCHECK || msg==BM_SETSTATE || msg==TBM_SETPOS ||
            msg==WM_LBUTTONDOWN || msg==WM_LBUTTONUP || msg==WM_LBUTTONDBLCLK ||
            msg==WM_KEYDOWN || msg==WM_KEYUP ||
            msg==WM_SETFOCUS || msg==WM_KILLFOCUS || msg==WM_UPDATEUISTATE ||
            msg==WM_WINDOWPOSCHANGED || msg==WM_SIZE || msg==WM_SETFONT || msg==WM_THEMECHANGED;
        // WM_SETREDRAW clears WS_VISIBLE. Doing that during button input can
        // cancel capture/focus and suppress BN_CLICKED, so repaint buttons without it.
        const bool outer=mutation && kind!=Button && !GetPropW(hwnd,L"ParallaxRT.NativeRedrawGuard");
        const bool visible=(GetWindowLongPtrW(hwnd,GWL_STYLE)&WS_VISIBLE)!=0;
        if(outer) {
            SetPropW(hwnd,L"ParallaxRT.NativeRedrawGuard",reinterpret_cast<HANDLE>(1));
            DefSubclassProc(hwnd,WM_SETREDRAW,FALSE,0);
        }
        LRESULT result=DefSubclassProc(hwnd,msg,wp,lp);
        if(kind==Combo&&(msg==WM_LBUTTONDOWN||msg==WM_LBUTTONUP||msg==CB_SHOWDROPDOWN||msg==CB_SETCURSEL||msg==WM_KEYDOWN||msg==WM_KEYUP||msg==WM_KILLFOCUS))PostMessageW(hwnd,WM_APP+377,0,0);
        if(outer && IsWindow(hwnd)) {
            DefSubclassProc(hwnd,WM_SETREDRAW,TRUE,0);
            if(!visible||GetPropW(hwnd,L"ParallaxRT.RequestedHidden")) ShowWindow(hwnd,SW_HIDE);
            RemovePropW(hwnd,L"ParallaxRT.NativeRedrawGuard");
            RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);
        }
        if(kind==Button&&mutation&&IsWindow(hwnd))RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_UPDATENOW);
        if (msg==WM_NCDESTROY) RemoveWindowSubclass(hwnd,controlProc,id);
        return result;
    }
};
} // namespace parallaxrt

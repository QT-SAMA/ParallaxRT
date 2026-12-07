#pragma once
#include <windows.h>
#include <commctrl.h>
#include <vector>
#include <algorithm>

namespace parallaxrt {
enum class AppPage : int { Home, Advanced, Export, Stream };
inline constexpr UINT PageReadyMessage=WM_APP+360,PageClosedMessage=WM_APP+361;
inline constexpr ULONG_PTR PageMountData=0x50414745;
struct PageMountRequest { HWND parent; };
inline bool embeddedPage(HWND hwnd){return GetPropW(hwnd,L"ParallaxRT.EmbeddedPage")!=nullptr;}
inline int embeddedOffset(HWND hwnd){RECT r{};GetClientRect(hwnd,&r);int dpi=GetDpiForWindow(hwnd);return (std::max)(0,(MulDiv(r.right,96,dpi)-int(reinterpret_cast<INT_PTR>(GetPropW(hwnd,L"ParallaxRT.EmbeddedPage"))))/2);}

// Render each child into its own DC: native controls and D2D controls both retain correct origins.
inline void printPageChildren(HWND hwnd,HDC dc) {
    for(HWND child=GetWindow(hwnd,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)) {
        if(!(GetWindowLongPtrW(child,GWL_STYLE)&WS_VISIBLE))continue;
        RECT r{};GetWindowRect(child,&r);MapWindowPoints(nullptr,hwnd,reinterpret_cast<POINT*>(&r),2);
        int w=r.right-r.left,h=r.bottom-r.top;if(w<=0||h<=0)continue;
        HDC memory=CreateCompatibleDC(dc);HBITMAP bitmap=memory?CreateCompatibleBitmap(dc,w,h):nullptr;
        if(!bitmap){if(memory)DeleteDC(memory);continue;}
        HGDIOBJ old=SelectObject(memory,bitmap);RECT local{0,0,w,h};SetDCBrushColor(memory,RGB(16,25,37));FillRect(memory,&local,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        wchar_t cls[32]{};GetClassNameW(child,cls,32);DWORD_PTR result=0;
        if(wcscmp(cls,L"Edit")==0)PrintWindow(child,memory,0);
        else SendMessageTimeoutW(child,WM_PRINTCLIENT,reinterpret_cast<WPARAM>(memory),PRF_CLIENT|PRF_ERASEBKGND,SMTO_ABORTIFHUNG,500,&result);
        BitBlt(dc,r.left,r.top,w,h,memory,0,0,SRCCOPY);
        SelectObject(memory,old);DeleteObject(bitmap);DeleteDC(memory);
    }
}
struct EmbeddedPageState {
    struct Item{HWND window;RECT bounds;};
    HWND parent;AppPage page;int baseWidth;std::vector<Item> items;
    void layout(HWND hwnd){RECT r{};GetClientRect(hwnd,&r);int offset=(std::max)(0,int((r.right-baseWidth)/2));HDWP batch=BeginDeferWindowPos(int(items.size()));for(auto& i:items){if(!IsWindow(i.window))continue;int top=i.bounds.top;int dpi=GetDpiForWindow(hwnd);
        if(top>=MulDiv(294,dpi,96)){bool status=GetPropW(i.window,L"ParallaxRT.CompactStatus")!=nullptr;top=r.bottom-MulDiv(status?54:42,dpi,96);}
        if(batch)batch=DeferWindowPos(batch,i.window,nullptr,i.bounds.left+offset,top,i.bounds.right-i.bounds.left,i.bounds.bottom-i.bounds.top,SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOCOPYBITS);}if(batch)EndDeferWindowPos(batch);InvalidateRect(hwnd,nullptr,FALSE);}
};
inline LRESULT CALLBACK embeddedPageProc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR data){
    auto* state=reinterpret_cast<EmbeddedPageState*>(data);
    if(msg==WM_SIZE&&wp!=SIZE_MINIMIZED)state->layout(hwnd);
    if(msg==WM_NCDESTROY){PostMessageW(state->parent,PageClosedMessage,WPARAM(state->page),reinterpret_cast<LPARAM>(hwnd));RemovePropW(hwnd,L"ParallaxRT.EmbeddedPage");RemoveWindowSubclass(hwnd,embeddedPageProc,id);delete state;}
    return DefSubclassProc(hwnd,msg,wp,lp);
}
inline void mountPage(HWND hwnd,HWND parent,AppPage page,int baseWidth=900){
    if(!IsWindow(parent))return;
    ShowWindow(hwnd,SW_HIDE);
    SetWindowLongPtrW(hwnd,GWL_STYLE,WS_CHILD|WS_CLIPCHILDREN|WS_CLIPSIBLINGS);
    SetWindowLongPtrW(hwnd,GWL_EXSTYLE,WS_EX_CONTROLPARENT|WS_EX_NOPARENTNOTIFY);
    SetParent(hwnd,parent);
    if(!embeddedPage(hwnd)){
        auto* state=new EmbeddedPageState{parent,page,MulDiv(baseWidth,GetDpiForWindow(hwnd),96),{}};
        for(HWND child=GetWindow(hwnd,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)){RECT r{};GetWindowRect(child,&r);MapWindowPoints(nullptr,hwnd,reinterpret_cast<POINT*>(&r),2);state->items.push_back({child,r});}
        SetPropW(hwnd,L"ParallaxRT.EmbeddedPage",reinterpret_cast<HANDLE>(INT_PTR(baseWidth)));
        SetWindowSubclass(hwnd,embeddedPageProc,0x7b01,reinterpret_cast<DWORD_PTR>(state));
    }
    SetWindowPos(hwnd,nullptr,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
    PostMessageW(parent,PageReadyMessage,WPARAM(page),reinterpret_cast<LPARAM>(hwnd));
}
}

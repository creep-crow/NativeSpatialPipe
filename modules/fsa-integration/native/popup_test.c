#include "fluent_menu.h"
#include <stdio.h>
#include <dwmapi.h>
#define CASE_WATCHDOG_TIMER 2u
#define CASE_WATCHDOG_MS 5000u
static int test_case,ticks,geometry_failed,phase,case_timed_out;
static int first_geometry_case=-1;
static const char *first_geometry_reason=NULL;
static POINT original_cursor;
static FSA_MenuState live_state;
static UINT live_action;
static RECT before_removal;
static void record_geometry_failure(const char *reason){
    if(!geometry_failed){
        first_geometry_case=test_case;
        first_geometry_reason=reason;
        printf("Popup case %d: FIRST geometry failure: %s\n",test_case,reason);
    }else{
        printf("Popup case %d: geometry failure: %s\n",test_case,reason);
    }
    geometry_failed=1;
}
static void open_extreme(HWND popup){
    SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
    for(int i=0;i<14;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
    SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);
    /* Row 7 is the "NS Extreme" submenu; capture-layout rows follow it. */
    SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
    for(int i=0;i<7;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
    SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);
}
static HWND find_popup_window(const wchar_t *title){
    return FindWindowW(L"FSAFluentPopup",title);
}
static HWND find_submenu_window(FSA_Text title_id){
    return find_popup_window(fsa_text(live_state.language,title_id));
}
static LRESULT CALLBACK owner_proc(HWND hwnd,UINT msg,WPARAM w,LPARAM l) {
    if(msg==FSA_WM_MENU_ACTION){
        live_action=(UINT)w;HWND popup=find_popup_window(L"Final Spatial Audio");
        if(w==311 && test_case>=35){live_state.extreme^=FSA_MENU_ROUTE_LOCK;live_state.frontend=5;fsa_popup_update(&live_state);phase=1;SetTimer(hwnd,1,250,NULL);return 0;}
        if(popup)SendMessageW(popup,WM_CLOSE,0,0);
        return 0;
    }
    if(msg==WM_TIMER) {
        if(w==CASE_WATCHDOG_TIMER){
            KillTimer(hwnd,1);KillTimer(hwnd,CASE_WATCHDOG_TIMER);
            case_timed_out=1;
            printf("Popup case %d: TIMEOUT (phase=%d ticks=%d)\n",test_case,phase,ticks);
            HWND popup=find_popup_window(L"Final Spatial Audio");
            if(popup){SendMessageW(popup,WM_CLOSE,0,0);if(IsWindow(popup))DestroyWindow(popup);}
            PostQuitMessage(1);
            return 0;
        }
        HWND popup=find_popup_window(L"Final Spatial Audio");
        if(!popup) {
            if(++ticks>25){
                KillTimer(hwnd,1);KillTimer(hwnd,CASE_WATCHDOG_TIMER);
                case_timed_out=1;
                printf("Popup case %d: TIMEOUT waiting for popup window (ticks=%d)\n",test_case,ticks);
                PostQuitMessage(1);
            }
            return 0;
        }
        KillTimer(hwnd,1);
        if(test_case>=39){
            SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
            int down=test_case==39?12:13;
            for(int i=0;i<down;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
            SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;
        }
        if(test_case>=35){
            if(test_case==36){SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);for(int i=0;i<4;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;}
            if(!phase){
                GetWindowRect(popup,&before_removal);SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);SendMessageW(popup,WM_KEYDOWN,VK_END,0);SendMessageW(popup,WM_KEYDOWN,VK_UP,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;
            }
            RECT now;GetWindowRect(popup,&now);
            int delta=(before_removal.bottom-before_removal.top)-(now.bottom-now.top);
            if((test_case==35 && delta<=0) || (test_case==37 && delta>=0))record_geometry_failure("route-lock height delta");
            if(!find_submenu_window(TXT_SUBMENU_ADVANCED))record_geometry_failure("route-lock advanced submenu missing");
            SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
            for(int i=0;i<(test_case==35?3:4);i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
            SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;
        }
        if(test_case>=30){
            if(!phase){
                GetWindowRect(popup,&before_removal);open_extreme(popup);
                if(test_case==32)live_state.available&=~((1u<<7)|(1u<<8)|(1u<<9)|(1u<<10));
                else live_state.extreme^=(test_case==31?2u:4u);
                fsa_popup_update(&live_state);phase=1;SetTimer(hwnd,1,60,NULL);
                return 0;
            }
            RECT now;GetWindowRect(popup,&now);
            int before=before_removal.bottom-before_removal.top,current=now.bottom-now.top;
            if(phase==1){
                if(test_case==34){SendMessageW(popup,WM_CLOSE,0,0);return 0;}
                if(test_case==33){
                    live_state.extreme|=4u;fsa_popup_update(&live_state);
                    SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);
                    SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
                    for(int i=0;i<4;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
                    SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;
                }
                BOOL animation=TRUE,client=TRUE;SystemParametersInfoW(SPI_GETMENUANIMATION,0,&animation,0);SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&client,0);
                if(animation && client && current>=before)record_geometry_failure("removal animation did not shrink");
                phase=2;SetTimer(hwnd,1,220,NULL);return 0;
            }
            UINT dpi=GetDpiForWindow(popup);int stride=(MulDiv(before,96,dpi)-41)/16;
            int expected=MulDiv(stride*(test_case==32?4:2),dpi,96);
            if(abs((before-current)-expected)>2 || now.bottom!=before_removal.bottom)record_geometry_failure("removal final height or bottom anchor");
            HWND advanced=find_submenu_window(TXT_SUBMENU_ADVANCED),extreme=find_submenu_window(TXT_NS_EXTREME);
            if(!advanced || !extreme || GetWindow(extreme,GW_OWNER)!=advanced)record_geometry_failure("removal submenu ownership");
            SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);
            SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
            for(int i=0;i<(test_case==31?5:4);i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
            SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;
        }
        if(test_case>=19){
            SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
            int down=test_case<26?3+test_case-19:14;
            for(int i=0;i<down;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
            if(test_case>=26){
                SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);
                SendMessageW(popup,WM_KEYDOWN,VK_END,0);
                SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);
                HWND child=find_submenu_window(TXT_NS_EXTREME);
                HWND advanced=find_submenu_window(TXT_SUBMENU_ADVANCED);
                RECT a,b;GetWindowRect(advanced,&a);if(!child || GetWindow(child,GW_OWNER)!=advanced)record_geometry_failure("NS Extreme submenu owner");
                else{GetWindowRect(child,&b);if(b.right>a.left && b.left<a.right)record_geometry_failure("NS Extreme submenu overlap");}
                SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
                SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);
                if(test_case>=28 && IsWindow(popup))SendMessageW(popup,WM_CLOSE,0,0);
                return 0;
            }
            SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);return 0;
        }
        if(test_case>=16) {
            SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
            for(int i=0;i<(test_case==18?3:test_case==17?1:0);i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
            SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);
            return 0;
        }
        if(test_case>=13) {
            if(test_case==13 || test_case==15){
                SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);
                for(int i=0;i<6;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);
                SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);
            } else {
                SendMessageW(popup,WM_KEYDOWN,VK_LEFT,0);
                SendMessageW(popup,WM_KEYDOWN,VK_END,0);
                SendMessageW(popup,WM_KEYDOWN,VK_UP,0);
                SendMessageW(popup,WM_KEYDOWN,VK_UP,0);
                SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);
            }
            return 0;
        }
        if(test_case==12) {
            if(phase==0) {
                SendMessageW(popup,WM_KEYDOWN,VK_LEFT,0);
                phase=1;SetTimer(hwnd,1,250,NULL);return 0;
            }
            HWND child=find_submenu_window(TXT_SUBMENU_ADVANCED);
            if(!child){record_geometry_failure("pointer submenu missing");SendMessageW(popup,WM_CLOSE,0,0);SetCursorPos(original_cursor.x,original_cursor.y);return 0;}
            UINT dpi=GetDpiForWindow(popup);
            if(phase==1) {
                POINT margin={MulDiv(3,dpi,96),MulDiv(389,dpi,96)},screen=margin;
                ClientToScreen(popup,&screen);SetCursorPos(screen.x,screen.y);
                SendMessageW(popup,WM_MOUSEMOVE,0,MAKELPARAM(margin.x,margin.y));
                if(!IsWindow(child))record_geometry_failure("pointer margin closed submenu");
                phase=2;SetTimer(hwnd,1,200,NULL);return 0;
            }
            if(phase==2) {
                POINT gap={-MulDiv(2,dpi,96),MulDiv(389,dpi,96)};ClientToScreen(popup,&gap);SetCursorPos(gap.x,gap.y);
                SendMessageW(popup,WM_MOUSELEAVE,0,0);
                phase=3;SetTimer(hwnd,1,200,NULL);return 0;
            }
            POINT row={MulDiv(70,dpi,96),MulDiv(24,dpi,96)},screen=row;
            ClientToScreen(child,&screen);SetCursorPos(screen.x,screen.y);
            SendMessageW(child,WM_MOUSEMOVE,0,MAKELPARAM(row.x,row.y));
            SendMessageW(child,WM_LBUTTONUP,0,MAKELPARAM(row.x,row.y));
            SetCursorPos(original_cursor.x,original_cursor.y);return 0;
        }
        if(test_case>=10) {
            if(phase==0) {
                HWND active_before=GetActiveWindow();
                SendMessageW(popup,WM_KEYDOWN,VK_LEFT,0);
                HWND child=find_submenu_window(TXT_SUBMENU_ADVANCED);
                DWORD border=0xfffffffeu;
                LRESULT activation=SendMessageW(child,WM_MOUSEACTIVATE,(WPARAM)popup,MAKELPARAM(HTCLIENT,WM_LBUTTONDOWN));
                HWND active_after=GetActiveWindow();
                if(!child || activation!=MA_NOACTIVATE || active_after==child || (active_before==popup && active_after!=popup)){
                    printf("Activation failure %d: child=%p active_before=%p active_after=%p root=%p result=%lld\n",test_case,(void*)child,(void*)active_before,(void*)active_after,(void*)popup,(long long)activation);
                    record_geometry_failure("submenu nonactivation");
                }
                /* Border color (DWMWA_BORDER_COLOR, 34) is a Windows 11+ setter-only attribute. */
                HRESULT border_hr=DwmSetWindowAttribute(popup,34,&border,sizeof(border));
                if(FAILED(border_hr)){
                    if(border_hr==E_INVALIDARG || border_hr==(HRESULT)0x80263001L /* DWM_E_COMPOSITIONDISABLED */){
                        printf("Popup case %d: border attribute 34 unsupported on this OS/desktop (0x%lx)\n",test_case,(unsigned long)border_hr);
                    }else{
                        printf("Border API failure: 0x%lx\n",(unsigned long)border_hr);
                        record_geometry_failure("border DWM attribute");
                    }
                }
                if(test_case==10) {
                    SendMessageW(popup,WM_MOUSEMOVE,0,MAKELPARAM(70,20));
                    if(IsWindow(child))record_geometry_failure("submenu did not close on hover away");
                    SendMessageW(popup,WM_CLOSE,0,0);return 0;
                }
                SetCursorPos(0,0);SendMessageW(popup,WM_MOUSELEAVE,0,0);
                phase=1;SetTimer(hwnd,1,750,NULL);return 0;
            }
            if(find_submenu_window(TXT_SUBMENU_ADVANCED) || !IsWindowVisible(popup))record_geometry_failure("submenu mouseleave dismiss");
            SendMessageW(popup,WM_CLOSE,0,0);SetCursorPos(original_cursor.x,original_cursor.y);return 0;
        }
        if(test_case>=8) {
            if(phase==0) {
                POINT at={70,389};UINT dpi=GetDpiForWindow(popup);at.x=MulDiv(at.x,dpi,96);at.y=MulDiv(at.y,dpi,96);
                POINT screen=at;ClientToScreen(popup,&screen);SetCursorPos(screen.x,screen.y);
                SendMessageW(popup,WM_MOUSEMOVE,0,MAKELPARAM(at.x,at.y));
                if(find_submenu_window(TXT_SUBMENU_ADVANCED))record_geometry_failure("submenu opened before hover delay");
                phase=1;SetTimer(hwnd,1,100,NULL);return 0;
            }
            if(phase==1) {
                if(find_submenu_window(TXT_SUBMENU_ADVANCED))record_geometry_failure("submenu opened too early");
                if(test_case==9) {
                    POINT screen={70,20};ClientToScreen(popup,&screen);SetCursorPos(screen.x,screen.y);
                    SendMessageW(popup,WM_MOUSELEAVE,0,0);
                }
                phase=2;SetTimer(hwnd,1,1100,NULL);return 0;
            }
            HWND child=find_submenu_window(TXT_SUBMENU_ADVANCED);
            if((test_case==8 && !child) || (test_case==9 && child))record_geometry_failure("submenu hover delay outcome");
            SendMessageW(popup,WM_CLOSE,0,0);SetCursorPos(original_cursor.x,original_cursor.y);return 0;
        }
        if(test_case==0) {SendMessageW(popup,WM_KEYDOWN,VK_END,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);}
        if(test_case==1) SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);
        if(test_case==2) {SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);SendMessageW(popup,WM_KEYDOWN,VK_SPACE,0);}
        if(test_case==4){
            RECT before,after,child_rect;GetWindowRect(popup,&before);
            SendMessageW(popup,WM_KEYDOWN,VK_LEFT,0);
            HWND child=find_submenu_window(TXT_SUBMENU_ADVANCED);
            GetWindowRect(popup,&after);
            if(!child || !IsWindowVisible(popup) || !EqualRect(&before,&after))record_geometry_failure("advanced submenu root stability");
            if(child){GetWindowRect(child,&child_rect);if(child_rect.right>before.left && child_rect.left<before.right)record_geometry_failure("advanced submenu overlap");}
            SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);}
        if(test_case==5){SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);for(int i=0;i<5;i++)SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);}
        if(test_case==6){SendMessageW(popup,WM_KEYDOWN,VK_HOME,0);SendMessageW(popup,WM_KEYDOWN,VK_DOWN,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);}
        if(test_case==7){SendMessageW(popup,WM_KEYDOWN,VK_RIGHT,0);SendMessageW(popup,WM_KEYDOWN,VK_ESCAPE,0);SendMessageW(popup,WM_KEYDOWN,VK_END,0);SendMessageW(popup,WM_KEYDOWN,VK_RETURN,0);}
        if(test_case==3) SendMessageW(popup,WM_ACTIVATE,WA_INACTIVE,0);
        return 0;
    }
    return DefWindowProcW(hwnd,msg,w,l);
}
static int run_suite(HWND owner,BOOL pointer_available,FSA_Language test_language) {
    const char *lang_name=test_language==FSA_EN?"en":"zh";
    geometry_failed=0;first_geometry_case=-1;first_geometry_reason=NULL;
    UINT expected[]={205,0,101,0,206,209,200,205,0,0,0,0,206,106,209,106,100,102,105,105,107,108,103,109,110,104,414,414,0,0,107,103,103,107,0,106,200,107,209,FSA_CMD_WEB_UI,FSA_CMD_WEB_CONFIG};int failed=0,skipped=0;
    for(test_case=0;test_case<41;test_case++) {
        if(!pointer_available && (test_case==8 || test_case==9 || test_case==12)){printf("[%s] SKIP popup pointer case %d: input desktop unavailable\n",lang_name,test_case);skipped++;continue;}
        ticks=phase=case_timed_out=0;live_action=0;GetCursorPos(&original_cursor);SetCursorPos(0,0);
        SetTimer(owner,1,250,NULL);
        SetTimer(owner,CASE_WATCHDOG_TIMER,CASE_WATCHDOG_MS,NULL);
        FSA_MenuState state={2,1,0,test_case>=19?2047u:test_case==6?1u:test_case==17?125u:127u,test_language,test_case>=14 && test_case<19,7,0,0,test_case==5?FSA_CP_READABLE:0u};
        if(test_case==26)state.edid=FSA_EDID_ELIGIBLE;
        if(test_case==27)state.edid=FSA_EDID_ELIGIBLE|FSA_EDID_SUPPORTED;
        if(test_case==29)state.edid=FSA_EDID_ELIGIBLE|FSA_EDID_BUSY;
        if(test_case==36 || test_case==37){state.extreme|=FSA_MENU_ROUTE_LOCK;state.frontend=5;}
        if(test_case==36){state.selected=6;state.nsp_locked=1;}
        if(test_case==38)state.extreme|=FSA_MENU_LOCK_PENDING;
        live_state=state;
        printf("[%s] Popup case %d: start expected=%u\n",lang_name,test_case,expected[test_case]);
        UINT actual=fsa_popup(owner,&state);
        if(test_case>=26 && test_case<30)actual=live_action;
        SetCursorPos(original_cursor.x,original_cursor.y);
        KillTimer(owner,1);
        KillTimer(owner,CASE_WATCHDOG_TIMER);
        printf("[%s] Popup case %d: end got=%u expected=%u geometry=%d timed_out=%d ticks=%d\n",lang_name,test_case,actual,expected[test_case],geometry_failed,case_timed_out,ticks);
        if(actual!=expected[test_case] || ticks>25 || case_timed_out) {failed=1;break;}
    }
    if(geometry_failed)printf("[%s] First geometry failure: case %d (%s)\n",lang_name,first_geometry_case,first_geometry_reason?first_geometry_reason:"unknown");
    printf("[%s] Popup command routing, submenu geometry, nonactivation and dismissal: %s; pointer cases skipped=%d\n",lang_name,(failed || geometry_failed)?"FAIL":"PASS",skipped);
    return failed || geometry_failed;
}
int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IONBF,0);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE instance=GetModuleHandleW(NULL);
    WNDCLASSW wc={0};wc.hInstance=instance;wc.lpfnWndProc=owner_proc;wc.lpszClassName=L"FSAPopupTestOwner";RegisterClassW(&wc);
    HWND owner=CreateWindowW(wc.lpszClassName,L"Popup test",0,0,0,0,0,NULL,NULL,instance,NULL);
    if(!owner)return 1;
    POINT pointer;GetCursorPos(&pointer);BOOL pointer_available=SetCursorPos(pointer.x,pointer.y);
    if(argc>1 && !strcmp(argv[1],"--preview")){
        FSA_MenuState preview={10,0,0,2047,FSA_EN,0,7,5,0,0};
        UINT command=fsa_popup(owner,&preview);printf("Preview command: %u\n",command);DestroyWindow(owner);return 0;
    }
    int status=0;
    if(argc>1 && !strcmp(argv[1],"en"))status=run_suite(owner,pointer_available,FSA_EN);
    else if(argc>1 && !strcmp(argv[1],"zh"))status=run_suite(owner,pointer_available,FSA_ZH);
    else {
        status|=run_suite(owner,pointer_available,FSA_EN);
        status|=run_suite(owner,pointer_available,FSA_ZH);
    }
    DestroyWindow(owner);return status;
}

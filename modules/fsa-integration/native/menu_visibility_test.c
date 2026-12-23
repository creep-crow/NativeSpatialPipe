/* Logic-only regression; no windows, audio endpoints, EDID or driver changes. */
#include "fluent_menu.c"
#include <assert.h>
static int row(UINT command){for(unsigned i=0;i<sizeof(main_commands)/sizeof(*main_commands);i++)if(main_commands[i]==command)return (int)i;return -1;}
static void check_ht(FSA_MenuState *s,UINT command,int visible){
    int i=row(command);assert(i>=0);
    assert(extra_visible(s,command)==visible);
    assert(((hidden_rows(s)&(1u<<i))==0)==visible);
    Popup p={0};p.state=*s;p.hidden=hidden_rows(s);
    assert(enabled(&p,i)==visible);
}
int main(void){
    Popup menu={0};menu.advanced=2;
    assert(count(&menu)==1 && command_at(&menu,0)==414);
    menu.state.edid=0;assert(!enabled(&menu,0) && !fsa_menu_checked(&menu.state,414));
    menu.state.edid=FSA_EDID_SUPPORTED;assert(!enabled(&menu,0) && fsa_menu_checked(&menu.state,414));
    menu.state.edid=FSA_EDID_ELIGIBLE;assert(enabled(&menu,0) && !fsa_menu_checked(&menu.state,414));
    menu.state.edid|=FSA_EDID_SUPPORTED;assert(enabled(&menu,0) && fsa_menu_checked(&menu.state,414));
    menu.state.edid|=FSA_EDID_BUSY;assert(!enabled(&menu,0));
    FSA_MenuState s={0};s.selected=-1;
    Popup main={0};main.state=s;main.state.nsp_locked=1;
    assert(enabled(&main,row(106)) && fsa_nsp_toggle_request(&main.state)==2);
    assert(!wcscmp(main_label(&main.state,row(106)),fsa_text(main.state.language,TXT_NSP_STOP)));
    main.state.nsp_locked=0;assert(!enabled(&main,row(106)));
    Popup advanced={0};advanced.advanced=1;assert(count(&advanced)==10);
    int emergency=0;for(int i=0;i<count(&advanced);i++){assert(command_at(&advanced,i)!=208);emergency+=command_at(&advanced,i)==209;}
    assert(emergency==1 && submenu_row(&advanced,7));
    assert(command_at(&advanced,8)==FSA_CMD_CAPTURE_LAYOUT && command_at(&advanced,9)==FSA_CMD_CAPTURE_IMPORT);
    FSA_MenuState capture_state={0};
    Popup capture_popup={0};capture_popup.advanced=1;capture_popup.state=capture_state;
    assert(!enabled(&capture_popup,8) && !enabled(&capture_popup,9));
    capture_state.capture=FSA_CP_READABLE;capture_popup.state=capture_state;
    assert(enabled(&capture_popup,8) && enabled(&capture_popup,9));
    assert(!fsa_menu_checked(&capture_state,FSA_CMD_CAPTURE_LAYOUT));
    capture_state.capture|=FSA_CP_READY|FSA_CP_AVAILABLE;capture_popup.state=capture_state;
    assert(fsa_menu_checked(&capture_state,FSA_CMD_CAPTURE_LAYOUT));
    capture_state.capture|=FSA_CP_BUSY;capture_popup.state=capture_state;
    assert(!enabled(&capture_popup,8) && !enabled(&capture_popup,9) &&
           fsa_menu_checked(&capture_state,FSA_CMD_CAPTURE_LAYOUT));
    capture_state.capture=FSA_CP_READABLE|FSA_CP_AVAILABLE;capture_state.nsp_locked=1;capture_popup.state=capture_state;
    assert(!enabled(&capture_popup,8) && !enabled(&capture_popup,9));
    check_ht(&s,103,0);check_ht(&s,104,0);
    s.available=1u<<3;check_ht(&s,103,1);check_ht(&s,104,0);
    s.available=1u<<4;check_ht(&s,103,0);check_ht(&s,104,1);
    s.available=(1u<<3)|(1u<<4);check_ht(&s,103,1);check_ht(&s,104,1);
    s.extreme=FSA_MENU_ROUTE_LOCK;check_ht(&s,103,0);check_ht(&s,104,0);
    s.extreme=0;s.available=~0u;
    assert(!extra_visible(&s,107) && !extra_visible(&s,108));
    s.extreme=2;assert(extra_visible(&s,107) && extra_visible(&s,109));assert(!extra_visible(&s,108));
    s.extreme=4;assert(extra_visible(&s,108) && extra_visible(&s,110));assert(!extra_visible(&s,107));
    s.available=0;assert(!extra_visible(&s,108) && !extra_visible(&s,110));
    assert(extra_visible(&s,100) && extra_visible(&s,105) && extra_visible(&s,106) && extra_visible(&s,FSA_CMD_WEB_UI) && extra_visible(&s,FSA_CMD_WEB_CONFIG) && extra_visible(&s,300));
    assert(row(FSA_CMD_WEB_UI)==MAIN_WEB_ROW && row(FSA_CMD_WEB_CONFIG)==MAIN_WEB_ROW+1 && row(300)==MAIN_ADVANCED_ROW);
    main.state.nsp_locked=1;main.state.available=0;
    assert(enabled(&main,row(FSA_CMD_WEB_UI)) && enabled(&main,row(FSA_CMD_WEB_CONFIG)));
    assert(!wcscmp(main_label(&main.state,row(FSA_CMD_WEB_UI)),fsa_text(FSA_EN,TXT_WEB_UI)));
    assert(!wcscmp(main_label(&main.state,row(FSA_CMD_WEB_CONFIG)),fsa_text(FSA_EN,TXT_WEB_CONFIG)));
    main.state.language=FSA_ZH;
    assert(!wcscmp(main_label(&main.state,row(FSA_CMD_WEB_UI)),fsa_text(FSA_ZH,TXT_WEB_UI)));
    assert(!wcscmp(main_label(&main.state,row(FSA_CMD_WEB_CONFIG)),fsa_text(FSA_ZH,TXT_WEB_CONFIG)));
    assert(!wcscmp(main_label(&main.state,row(103)),fsa_text(FSA_ZH,TXT_ATMOS_HT)));
    assert(!wcscmp(main_label(&main.state,row(104)),fsa_text(FSA_ZH,TXT_DTS_HT)));
    assert(!wcscmp(advanced_label(FSA_ZH,6),fsa_text(FSA_ZH,TXT_NSP_LOCK)));
    assert(!wcscmp(advanced_label(FSA_ZH,ADVANCED_EXTREME_ROW),fsa_text(FSA_ZH,TXT_NS_EXTREME)));
    menu.state.language=FSA_ZH;
    assert(!wcscmp(label_at(&menu,0),fsa_text(FSA_ZH,TXT_HT_SUPPORT)));
    menu.state.language=FSA_EN;
    assert(!wcscmp(label_at(&menu,0),fsa_text(FSA_EN,TXT_HT_SUPPORT)));
    puts("PASS independent HT availability, hidden rows and interaction, Web UI entries, route lock, existing enumeration groups and other entries");
    return 0;
}

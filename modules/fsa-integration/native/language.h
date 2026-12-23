#ifndef FSA_LANGUAGE_H
#define FSA_LANGUAGE_H
#include <windows.h>
#include <wchar.h>

typedef enum { FSA_EN, FSA_ZH } FSA_Language;
typedef enum {
    TXT_STEREO, TXT_51, TXT_71, TXT_ATMOS, TXT_DTS, TXT_AUTO, TXT_ADVANCED,
    TXT_EXIT, TXT_CAPTURE, TXT_EDIT, TXT_RELOAD, TXT_LOG, TXT_STARTUP,
    TXT_READING, TXT_CAPTURED, TXT_INIT_FAILED, TXT_COM_FAILED, TXT_UNAVAILABLE,
    TXT_READY, TXT_SWITCHING, TXT_VERIFIED, TXT_SWITCH_FAILED, TXT_UNKNOWN,
    TXT_MANUAL, TXT_STARTUP_FAILED, TXT_NO_SPATIAL, TXT_CAPTURE_OK, TXT_CAPTURE_FAILED,
    TXT_NSP, TXT_NSP_STOP, TXT_NSP_EMERGENCY, TXT_SONIC,
    TXT_CAPTURE_LAYOUT, TXT_CAPTURE_LAYOUT_IMPORT, TXT_CAPTURE_LAYOUT_UPDATED,
    TXT_CAPTURE_LAYOUT_FAILED,
    TXT_WEB_UI, TXT_WEB_CONFIG, TXT_WEB_START_FAILED, TXT_WEB_TIMEOUT, TXT_TRAY_WEB_HINT,
    TXT_ATMOS_HEADPHONES, TXT_ATMOS_SPEAKERS, TXT_ATMOS_HT,
    TXT_DTS_HEADPHONES, TXT_DTS_ULTRA, TXT_DTS_HT,
    TXT_HT_SUPPORT, TXT_NS_EXTREME, TXT_NSP_LOCK, TXT_SUBMENU_ADVANCED,
    TXT_EXIT_STOPPING_NSP, TXT_EXIT_WAITING_EDID, TXT_EXIT_AWAITING_STOP,
    TXT_EDID_WRITING, TXT_NSP_LOCK_SELECT_FIRST, TXT_NSP_FRONTEND_VERIFIED,
    TXT_NSP_STARTING_STOPPING, TXT_NSP_UNKNOWN_FAULT, TXT_NSP_STOPPING_SWITCH,
    TXT_NSP_EMERGENCY_FAILED,
    TXT_EDID_VERIFIED_NOTICE, TXT_EDID_FAILED_NOTICE,
    TXT_COUNT
} FSA_Text;

/* Select once before starting the worker. All Chinese UI sublanguages qualify;
   keyboard layout, regional formats and the system ANSI code page do not. */
static inline FSA_Language fsa_select_language(const wchar_t *setting, LANGID ui) {
    if(setting && !_wcsicmp(setting,L"en")) return FSA_EN;
    if(setting && !_wcsicmp(setting,L"zh")) return FSA_ZH;
    return PRIMARYLANGID(ui)==LANG_CHINESE?FSA_ZH:FSA_EN;
}
static inline const wchar_t *fsa_text(FSA_Language language,FSA_Text id) {
    static const wchar_t *const strings[TXT_COUNT][2]={
        {L"Stereo",L"Stereo"}, {L"5.1 Surround",L"5.1 Surround"},
        {L"7.1 Surround",L"7.1 Surround"}, {L"Dolby Atmos",L"Dolby Atmos"}, {L"DTS:X",L"DTS:X"},
        {L"Auto switch",L"自动切换"}, {L"Advanced",L"高级"}, {L"Exit",L"退出"},
        {L"Capture intent",L"意图捕获"}, {L"Edit rules",L"编辑规则"},
        {L"Reload rules",L"重新加载规则"}, {L"View log",L"查看日志"},
        {L"Start with Windows",L"开机自启"},
        {L"Reading audio status",L"正在读取音频状态"},
        {L"Intent captured and saved",L"意图已捕获并保存"},
        {L"Profile initialization failed; see log",L"配置初始化失败；请查看日志"},
        {L"COM initialization failed",L"COM 初始化失败"},
        {L"Endpoint unavailable",L"音频设备不可用"}, {L"Ready",L"就绪"},
        {L"Switching...",L"正在切换…"}, {L"Verified",L"已验证"},
        {L"Switch failed; see log (30s backoff)",L"切换失败；请查看日志（30 秒后重试）"},
        {L"Custom / unknown",L"自定义 / 未知"}, {L"Manual lock",L"手动锁定"},
        {L"Unable to update startup settings.",L"无法更新开机自启设置。"},
        {L"The current output device reports no available home theater spatial audio mode (Dolby Atmos / DTS:X). This may depend on the device, connection or spatial audio components. Unavailable modes are disabled; supported standard modes remain available.",
         L"当前输出设备未报告可用的家庭影院空间音频模式（Dolby Atmos / DTS:X）。可能与设备、连接方式或空间音频组件有关。不可用的模式已置灰；可继续使用支持的标准模式。"},
        {L"The current Windows audio settings have been captured and saved to the corresponding mode profile.",L"已捕获当前系统音频设置，并更新对应模式的配置。"},
        {L"Capture failed: the current state is not a supported mode, or the profile could not be saved. See the log for details.",L"捕获失败：当前状态无法识别为受支持模式，或配置无法保存。请查看日志。"}
        ,{L"NSp",L"NSp"}
        ,{L"Stop NSp",L"\u505c\u6b62 NSp"}
        ,{L"Emergency stop NSp",L"\u6025\u505c NSp"}
        ,{L"Windows Sonic",L"Windows Sonic"}
        ,{L"Capture layout",L"\u6355\u83b7\u5e03\u5c40"}
        ,{L"Import layout...",L"\u5bfc\u5165\u5e03\u5c40\u2026"}
        ,{L"The capture layout for this Windows build is ready.",L"\u5f53\u524d Windows \u7248\u672c\u7684\u6355\u83b7\u5e03\u5c40\u5df2\u5c31\u7eea\u3002"}
        ,{L"Capture layout update failed. See the log for details.",L"\u6355\u83b7\u5e03\u5c40\u66f4\u65b0\u5931\u8d25\u3002\u8be6\u60c5\u89c1\u65e5\u5fd7\u3002"}
        ,{L"Open Web UI",L"\u6253\u5f00\u7f51\u9875\u754c\u9762"}
        ,{L"Configuration",L"\u914d\u7f6e"}
        ,{L"Unable to start the local Web UI host. Audio mode switching remains available. See the FSA log for details.",L"\u65e0\u6cd5\u542f\u52a8\u672c\u5730\u7f51\u9875\u754c\u9762\u5bbf\u4e3b\u3002\u97f3\u9891\u6a21\u5f0f\u5207\u6362\u4ecd\u53ef\u6b63\u5e38\u4f7f\u7528\uff0c\u8bf7\u67e5\u770b FSA \u65e5\u5fd7\u4e86\u89e3\u8be6\u60c5\u3002"}
        ,{L"The local Web UI host did not respond on 127.0.0.1:8767 in time. Audio mode switching remains available. See the FSA log for details.",L"\u672c\u5730\u7f51\u9875\u754c\u9762\u5bbf\u4e3b\u672a\u5728\u89c4\u5b9a\u65f6\u95f4\u5185\u54cd\u5e94 127.0.0.1:8767\u3002\u97f3\u9891\u6a21\u5f0f\u5207\u6362\u4ecd\u53ef\u6b63\u5e38\u4f7f\u7528\uff0c\u8bf7\u67e5\u770b FSA \u65e5\u5fd7\u4e86\u89e3\u8be6\u60c5\u3002"}
        ,{L"Web UI: 127.0.0.1:8767",L"\u7f51\u9875\u754c\u9762: 127.0.0.1:8767"}
        ,{L"Dolby Atmos (Headphones)",L"Dolby Atmos\uff08\u8033\u673a\uff09"}
        ,{L"Dolby Atmos (Speakers)",L"Dolby Atmos\uff08\u626c\u58f0\u5668\uff09"}
        ,{L"Dolby Atmos (Home Theater)",L"Dolby Atmos\uff08\u5bb6\u5ead\u5f71\u9662\uff09"}
        ,{L"DTS Headphone:X",L"DTS Headphone:X"}
        ,{L"DTS:X Ultra",L"DTS:X Ultra"}
        ,{L"DTS:X (Home Theater)",L"DTS:X\uff08\u5bb6\u5ead\u5f71\u9662\uff09"}
        ,{L"HT Support",L"HT \u652f\u6301"}
        ,{L"NS Extreme",L"NS \u6269\u5c55"}
        ,{L"NSp Lock",L"NSp \u9501\u5b9a"}
        ,{L"Final Spatial Audio Advanced",L"Final Spatial Audio \u9ad8\u7ea7"}
        ,{L"Stopping NSp and verifying exit...",L"\u6b63\u5728\u505c\u6b62 NSp \u5e76\u9a8c\u8bc1\u9000\u51fa\u2026"}
        ,{L"Waiting for EDID operation before exit",L"\u7b49\u5f85 EDID \u64cd\u4f5c\u5b8c\u6210\u540e\u9000\u51fa"}
        ,{L"Exit awaiting stop verification; emergency stop remains available",L"\u9000\u51fa\u7b49\u5f85\u505c\u6b62\u9a8c\u8bc1\uff1b\u53ef\u91cd\u8bd5\u6025\u505c\uff0c\u6258\u76d8\u4ecd\u53ef\u64cd\u4f5c"}
        ,{L"Writing EDID and reloading the display driver",L"\u6b63\u5728\u5199\u5165 EDID \u5e76\u91cd\u8f7d\u663e\u793a\u9a71\u52a8"}
        ,{L"NSp Lock: select an active spatial format first",L"NSp \u9501\u5b9a\uff1a\u8bf7\u5148\u9009\u62e9\u6d3b\u52a8\u7684\u7a7a\u95f4\u97f3\u9891\u683c\u5f0f"}
        ,{L"NSp frontend: verified",L"NSp \u524d\u7aef\uff1a\u5df2\u9a8c\u8bc1"}
        ,{L"NSp: starting / stopping",L"NSp\uff1a\u6b63\u5728\u542f\u52a8 / \u505c\u6b62"}
        ,{L"NSp: unknown / fault locked",L"NSp\uff1a\u672a\u77e5 / \u6545\u969c\u9501\u5b9a"}
        ,{L"NSp: stopping before audio mode switch",L"NSp\uff1a\u5207\u6362\u97f3\u9891\u6a21\u5f0f\u524d\u6b63\u5728\u505c\u6b62"}
        ,{L"Sonic NSp: emergency dispatch failed",L"Sonic NSp\uff1a\u6025\u505c\u6d3e\u53d1\u5931\u8d25"}
        ,{L"HT capability verified. The menu has been refreshed.",L"HT \u80fd\u529b\u56de\u9a8c\u901a\u8fc7\uff0c\u83dc\u5355\u5df2\u5237\u65b0\u3002"}
        ,{L"EDID initialization did not verify. See result.json at the path in the FSA log; any applied transaction is retained.",L"EDID \u521d\u59cb\u5316\u672a\u901a\u8fc7\u3002\u8bf7\u67e5\u770b FSA \u65e5\u5fd7\u6307\u5411\u7684 result.json\uff1b\u82e5\u5df2\u5199\u5165\uff0c\u4e8b\u52a1\u4e0e\u6062\u590d\u8bb0\u5f55\u4f1a\u4fdd\u7559\u3002"}
    };
    if((unsigned)id>=TXT_COUNT) return L"";
    return strings[id][language==FSA_ZH?FSA_ZH:FSA_EN];
}
#endif

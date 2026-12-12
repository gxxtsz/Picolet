#pragma once

#define IDI_PICOLET             101
#define IDD_HOTKEYS             102
#define IDD_SELECTION_SIZE      103
#define IDD_STARTUP_PATHS       104
#define IDD_PRIVACY             105
#define IDD_SPLIT               106
#define IDD_CAPTURE_COUNTDOWN   107
#define IDD_QUICK_SAVE          108

// 延时截图和快速保存分别拥有独立窗口。倒计时取消、快速保存的确认与取消使用标准命令。
#define IDC_CAPTURE_REMAINING  1060
#define IDC_QUICK_DIRECTORY    1061
#define IDC_QUICK_BROWSE       1062
#define IDC_QUICK_PATTERN      1063
#define IDC_QUICK_PREVIEW      1064
#define IDC_QUICK_STATUS       1065
#define IDC_QUICK_RESET        1066

// 长图分段导出对话框使用原始物理行号，参数只影响本次导出。
#define IDC_SPLIT_HEIGHT       1050
#define IDC_SPLIT_OVERLAP      1051
#define IDC_SPLIT_AVOID        1052
#define IDC_SPLIT_PREVIEW      1053
#define IDC_SPLIT_RESET        1054
#define IDC_SPLIT_DETAIL       1055
#define IDC_SPLIT_STATUS       1056
#define IDC_SPLIT_PREVIOUS     1057
#define IDC_SPLIT_NEXT         1058
#define IDC_SPLIT_ROW          1059

// 隐私管理只读展示会话历史和临时文件统计，任何操作均交还主窗口处理。
#define IDC_HISTORY_TOGGLE     1040
#define IDC_HISTORY_CLEAR      1041
#define IDC_HISTORY_LIST       1042
#define IDC_HISTORY_PREVIEW    1043
#define IDC_HISTORY_COPY       1044
#define IDC_HISTORY_SAVE       1045
#define IDC_HISTORY_PIN        1046
#define IDC_HISTORY_STATUS     1047
#define IDC_GIF_CLEAR          1048
#define IDC_GIF_USAGE          1049

// 连续编号与 Shortcut 枚举顺序对应。重做和长截图分别追加在原有命令末尾，旧编号保持不变。
#define IDC_SHORTCUT_FIRST     1001
#define IDC_CLEAR_FIRST        1011
#define IDC_SHORTCUT_STATUS    1021
#define IDC_SHORTCUT_RESTORE   1022
#define IDC_STARTUP_ENABLE     1023
#define IDC_STARTUP_STATUS     1024
#define IDC_APP_VERSION        1025
#define IDC_PIN_RIGHT_CLOSE    1026

// 设置窗口仅在检测到自启动登记不一致时显示“查看路径”。新窗口只读，不提交设置。
#define IDC_STARTUP_PATHS      1027
#define IDC_STARTUP_PREVIOUS   1028
#define IDC_STARTUP_CURRENT    1029

// 选区尺寸对话框使用独立编号，宽高字段均表示冻结画面中的实际像素。
#define IDC_SELECTION_WIDTH    1031
#define IDC_SELECTION_HEIGHT   1032
#define IDC_SELECTION_HINT     1033

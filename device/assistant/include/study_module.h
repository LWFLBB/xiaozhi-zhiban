#ifndef STUDY_MODULE_H
#define STUDY_MODULE_H

#include <stddef.h>

/**
 * @brief 处理汉字学习与本地账本 MCP 工具 (self.study.hanzi)
 * @param action  "next" | "show" | "master" | "review" | "status" | "close"
 * @param ch      汉字 (可空)
 * @param pinyin  拼音 (可空)
 * @param words   组词 (可空)
 * @param hint    记忆提示 (可空)
 * @param quiz    1=考一考模式(隐藏拼音), 0=学习模式
 * @param out     返回给大模型的文本结果
 * @param out_sz  缓冲区大小
 * @return 0成功, -1失败
 */
int study_hanzi_exec(const char *action, const char *ch, const char *pinyin,
                     const char *words, const char *hint, int quiz,
                     char *out, size_t out_sz);

/**
 * @brief 处理每日刷牙待办与可视化倒计时 MCP 工具 (self.habit.brush)
 * @param action   "start" | "done" | "stop"
 * @param slot     "am" | "pm" | "" (空则按当前时间自动判断)
 * @param seconds  倒计时秒数 (<=0 默认120秒)
 * @param out      返回给大模型的文本结果
 * @param out_sz   缓冲区大小
 * @return 0成功, -1失败
 */
int study_brush_exec(const char *action, const char *slot, int seconds,
                     char *out, size_t out_sz);

/**
 * @brief 处理 20 以内数学启蒙 & 凑十法十格阵可视化 MCP 工具 (self.study.math)
 * @param action  "show" | "hint" | "correct" | "close"
 * @param a       第一个数 (0~20)
 * @param b       第二个数 (0~20)
 * @param op      "+" 或 "-"
 * @param hint    1=显示凑十借位/拆分提示, 0=正常出题
 * @param out     返回给大模型的文本结果
 * @param out_sz  缓冲区大小
 */
int study_math_exec(const char *action, int a, int b, const char *op, int hint,
                    char *out, size_t out_sz);

/**
 * @brief 处理小学必背古诗可视化跟背与接龙翻牌 MCP 工具 (self.study.poem)
 * @param action  "next" | "show" | "quiz" | "master" | "close"
 * @param title   诗名 (可空，支持模糊匹配内置 20 首必背古诗或自定义)
 * @param author  朝代作者 (自定义时可选)
 * @param lines   4句诗用 '|' 分隔 (自定义时可选)
 * @param meaning 白话意境说明 (自定义时可选)
 * @param highlight 高亮第几句 (1~4, 0=不单独高亮)
 * @param reveal  接龙模式已翻开前几句 (0~4, -1=全部显示)
 */
int study_poem_exec(const char *action, const char *title, const char *author,
                    const char *lines, const char *meaning, int highlight, int reveal,
                    char *out, size_t out_sz);

/**
 * @brief 处理小学英语课标分级单词卡 MCP 工具 (self.study.english)
 * @param action  "next" | "show" | "quiz" | "master" | "level" | "status" | "close"
 * @param word    指定单词（可空）
 * @param level   可选分级筛选 "all" | "L1" | "L2" | "L3" | "custom"
 * @param quiz    1=考一考模式(隐藏中文并挖空例句), 0=学习模式
 * @param out     返回给大模型的文本结果
 * @param out_sz  缓冲区大小
 */
int study_english_exec(const char *action, const char *word, const char *level,
                       int quiz, char *out, size_t out_sz);

#endif /* STUDY_MODULE_H */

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

#endif /* STUDY_MODULE_H */

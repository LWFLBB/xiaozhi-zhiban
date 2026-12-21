/**
 * @file study_module.c
 * @brief 小学必学汉字学习 + 本地精准账本模块
 *
 * 本地账本: /var/upgrade/study_ledger.conf (断电持久化)
 * 屏幕联动: /tmp/study_card.json (由 zhiban_clock / launcher 实时渲染)
 */

#include "study_module.h"
#include "plog.h"
#include "../../xwebd/include/zhiban_license.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LEDGER_PATH  "/var/upgrade/study_ledger.conf"
#define LEDGER_TMP   "/var/upgrade/study_ledger.conf.tmp"
#define TRIAL_PATH   "/var/upgrade/study_trial.conf"
#define TRIAL_PER_DAY 3
#define PROFILE_PATH "/var/upgrade/profile.conf"
#define CARD_PATH    "/tmp/study_card.json"
#define CARD_TMP     "/tmp/study_card.json.tmp"

typedef struct {
    char child_name[32];
    char bot_name[32];
} StudyProfile;

static void profile_load(StudyProfile *p)
{
    snprintf(p->child_name, sizeof(p->child_name), "小宝贝");
    snprintf(p->bot_name, sizeof(p->bot_name), "小伙伴");
    FILE *f = fopen(PROFILE_PATH, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (strncmp(line, "child_name=", 11) == 0 && line[11])
            snprintf(p->child_name, sizeof(p->child_name), "%s", line + 11);
        else if (strncmp(line, "bot_name=", 9) == 0 && line[9])
            snprintf(p->bot_name, sizeof(p->bot_name), "%s", line + 9);
    }
    fclose(f);
}

typedef struct {
    const char *ch;
    const char *pinyin;
    const char *words;
    const char *hint;
} HanziItem;

/* 精选 120 个部编版小学一年级高频必学核心汉字（由浅入深） */
static const HanziItem g_hanzi_bank[] = {
    /* 第一组：天地人与数字 */
    {"天", "tiān", "蓝天 · 白天 · 天气", "大字头顶一横，像高高的天空"},
    {"地", "dì",   "大地 · 地上 · 草地", "左边是土，脚下踩着的大地"},
    {"人", "rén",  "大人 · 人们 · 好人", "一撇一捺，像人迈开双腿站立"},
    {"你", "nǐ",   "你好 · 你们 · 你的", "单人旁，指着对面的好朋友"},
    {"我", "wǒ",   "我们 · 我的 · 自我", "说自己时就用我字"},
    {"他", "tā",   "他们 · 他的 · 其他", "单人旁加也，指旁边的他"},
    {"一", "yī",   "一个 · 第一 · 一起", "平平的一横，最简单的数字"},
    {"二", "èr",   "二月 · 第二 · 一二", "上短下长两横，就是数字二"},
    {"三", "sān",  "三个 · 三月 · 三天", "三道横线排整齐，中间最短"},
    {"四", "sì",   "四个 · 四季 · 四方", "方方正正像窗户，里面藏着儿"},
    {"五", "wǔ",   "五个 · 五星 · 五月", "数字五，一只手有五根手指"},
    {"六", "liù",  "六个 · 六一 · 六月", "点横下面两点，像小人张开腿"},
    {"七", "qī",   "七个 · 七天 · 七彩", "一横配竖弯钩，像弯弯的滑梯"},
    {"八", "bā",   "八个 · 八月 · 八方", "一撇一捺分开站，像小胡子"},
    {"九", "jiǔ",  "九个 · 九月 · 九天", "一撇配横折弯钩，差一就到十"},
    {"十", "shí",  "十个 · 十月 · 十分", "一横一竖交叉，像十字路口"},

    /* 第二组：身体与自然象形 */
    {"口", "kǒu",  "口水 · 门口 · 开口", "方方正正像张开的小嘴巴"},
    {"耳", "ěr",   "耳朵 · 木耳 · 左耳", "听声音的小耳朵，横画排排站"},
    {"目", "mù",   "目光 · 题目 · 耳目", "竖起来的眼睛，里面两横是眼珠"},
    {"手", "shǒu", "小手 · 洗手 · 拍手", "拍拍小手，中间弯钩像手腕"},
    {"足", "zú",   "足球 · 手足 · 满足", "上面的口像膝盖，下面像大脚丫"},
    {"日", "rì",   "太阳 · 生日 · 今日", "圆圆的太阳，中间一横在发光"},
    {"月", "yuè",  "月亮 · 月饼 · 一月", "弯弯的月牙，挂在夜空里"},
    {"水", "shuǐ", "喝水 · 水果 · 河水", "中间一条小溪，两边溅起水花"},
    {"火", "huǒ",  "大火 · 火车 · 烟火", "像一团向上跳动燃烧的火苗"},
    {"山", "shān", "大山 · 上山 · 山坡", "三座高高低低的山峰连在一起"},
    {"石", "shí",  "石头 · 宝石 · 石桥", "山崖下面落着一块圆石头"},
    {"田", "tián", "田地 · 种田 · 农田", "方方正正的农田，分成四小块"},
    {"禾", "hé",   "禾苗 · 稻禾 · 锄禾", "木字头顶一撇，像低头的稻穗"},
    {"云", "yún",  "白云 · 乌云 · 云朵", "天上飘着软绵绵的小白云"},
    {"雨", "yǔ",   "下雨 · 雨伞 · 大雨", "窗外滴滴答答落下的四滴雨点"},
    {"风", "fēng", "大风 · 春风 · 风筝", "大风呼呼吹，风筝飞上天"},
    {"花", "huā",  "花朵 · 红花 · 开花", "草字头，草丛里开出漂亮花朵"},
    {"鸟", "niǎo", "小鸟 · 飞鸟 · 鸟窝", "一点像鸟眼睛，长尾巴在下面"},
    {"虫", "chóng","小虫 · 毛毛虫 · 萤火虫", "像一条扭来扭去的小青虫"},

    /* 第三组：方位、反义与家庭 */
    {"上", "shàng","上下 · 上学 · 早上", "一竖站在横线上，指向高处"},
    {"下", "xià",  "下面 · 下雨 · 坐下", "一横在顶上，一点落在下面"},
    {"大", "dà",   "大人 · 大小 · 大象", "人字张开双臂，表示很大很大"},
    {"小", "xiǎo", "小孩 · 大小 · 小猫", "竖钩两边小点点，乖巧又迷你"},
    {"多", "duō",  "多少 · 很多 · 多谢", "两个夕叠在一起，越来越多"},
    {"少", "shǎo", "多少 · 很少 · 少年", "小字下面加一撇，变少了一点"},
    {"左", "zuǒ",  "左边 · 左手 · 左右", "左下面是个工字，左手帮帮忙"},
    {"右", "yòu",  "右边 · 右手 · 左右", "右下面是个口字，右手拿勺吃饭"},
    {"前", "qián", "前面 · 以前 · 往前", "走在最前面，勇敢向前冲"},
    {"后", "hòu",  "后面 · 以后 · 后来", "排在后面，一步一步跟上来"},
    {"爸", "bà",   "爸爸 · 老爸 · 爸妈", "父字头下面巴，最爱我的爸爸"},
    {"妈", "mā",   "妈妈 · 姑妈 · 爸妈", "女字旁加马，温柔亲切的妈妈"},
    {"爷", "yé",   "爷爷 · 老爷 · 爷孙", "父字头下面节，笑眯眯的爷爷"},
    {"奶", "nǎi",  "奶奶 · 牛奶 · 酸奶", "女字旁加乃，慈祥的奶奶和牛奶"},
    {"哥", "gē",   "哥哥 · 大哥 · 表哥", "两个可叠在一起，高高的哥哥"},
    {"姐", "jiě",  "姐姐 · 大姐 · 姐妹", "女字旁加且，爱照顾人的姐姐"},
    {"弟", "dì",   "弟弟 · 兄弟 · 表弟", "乖巧可爱的小弟弟"},
    {"妹", "mèi",  "妹妹 · 姐妹 · 表妹", "女字旁加未，甜美的小妹妹"},

    /* 第四组：四季、自然与颜色 */
    {"春", "chūn", "春天 · 春风 · 春节", "三人看日出，暖暖的春天来啦"},
    {"夏", "xià",  "夏天 · 夏季 · 夏日", "太阳火辣辣，吃西瓜的夏天"},
    {"秋", "qiū",  "秋天 · 秋风 · 中秋", "禾苗遇上火，稻谷金黄的秋天"},
    {"冬", "dōng", "冬天 · 冬瓜 · 过冬", "下面两点像冰块，下雪的冬天"},
    {"雪", "xuě",  "下雪 · 雪人 · 白雪", "雨字头，冬天飘落的洁白雪花"},
    {"草", "cǎo",  "小草 · 草地 · 青草", "草字头下面早，春天早早发芽"},
    {"木", "mù",   "木头 · 树木 · 积木", "像一棵笔直大树，枝叶加树根"},
    {"林", "lín",  "树林 · 森林 · 竹林", "两个木并排站，变成小树林"},
    {"森", "sēn",  "森林 · 阴森 · 森严", "三个木挤一起，茂密的大森林"},
    {"土", "tǔ",   "土地 · 泥土 · 土豆", "两横一竖像地里冒出的小土堆"},
    {"红", "hóng", "红色 · 红花 · 西红柿", "绞丝旁加工，鲜艳的大红色"},
    {"黄", "huáng","黄色 · 黄瓜 · 金黄", "像香蕉和向日葵一样的金黄色"},
    {"蓝", "lán",  "蓝色 · 蓝天 · 蓝莓", "草字头，像大海和天空的蓝色"},
    {"绿", "lǜ",   "绿色 · 绿叶 · 绿草", "绞丝旁，像嫩叶和小草的绿色"},
    {"白", "bái",  "白云 · 白色 · 白天", "日字头顶加一撇，洁白又明亮"},
    {"黑", "hēi",  "黑色 · 黑夜 · 黑板", "下面四点像烟熏，深深的黑色"},

    /* 第五组：常见动物与水果食物 */
    {"猫", "māo",  "小猫 · 熊猫 · 猫咪", "反犬旁，喵喵叫的爱捉老鼠小猫"},
    {"狗", "gǒu",  "小狗 · 热狗 · 狗狗", "反犬旁加句，汪汪叫的忠诚小狗"},
    {"牛", "niú",  "小牛 · 牛奶 · 水牛", "头顶弯弯牛角，爱吃青草产牛奶"},
    {"羊", "yáng", "小羊 · 山羊 · 羊毛", "头顶两只羊角，咩咩叫的小白羊"},
    {"马", "mǎ",   "小马 · 马车 · 斑马", "哒哒哒奔跑的骏马，背上能骑人"},
    {"鱼", "yú",   "小鱼 · 金鱼 · 钓鱼", "田字像鱼鳞，水里游来游去"},
    {"鸡", "jī",   "小鸡 · 鸡蛋 · 公鸡", "又加鸟，喔喔叫早起的大公鸡"},
    {"鸭", "yā",   "小鸭 · 鸭子 · 烤鸭", "甲加鸟，嘎嘎叫会游泳的小鸭子"},
    {"兔", "tù",   "兔子 · 小白兔 · 玉兔", "长耳朵短尾巴，最后一点是小尾巴"},
    {"果", "guǒ",  "水果 · 苹果 · 果汁", "树上结出圆圆甜甜的大果子"},
    {"瓜", "guā",  "西瓜 · 南瓜 · 黄瓜", "藤蔓上挂着圆滚滚的大西瓜"},
    {"米", "mǐ",   "大米 · 米饭 · 玉米", "白白香香的小米粒，营养又好吃"},
    {"饭", "fàn",  "吃饭 · 米饭 · 晚饭", "食字旁加反，香喷喷的大米饭"},
    {"菜", "cài",  "青菜 · 蔬菜 · 炒菜", "草字头加采，多吃青菜长高高"},
    {"蛋", "dàn",  "鸡蛋 · 蛋糕 · 鹅蛋", "圆圆营养的鸡蛋，还有生日蛋糕"},
    {"糖", "táng", "糖果 · 白糖 · 棒棒糖", "米字旁，甜甜的糖果吃完要刷牙"},

    /* 第六组：日常动作与校园生活 */
    {"看", "kàn",  "看见 · 看书 · 好看", "手搭在眼睛上，向远处仔细看"},
    {"听", "tīng", "听话 · 听歌 · 动听", "口字旁加斤，竖起耳朵认真听"},
    {"说", "shuō", "说话 · 听说 · 说明", "言字旁，张开嘴巴清楚地说话"},
    {"读", "dú",   "读书 · 朗读 · 阅读", "言字旁加卖，大声朗读好故事"},
    {"写", "xiě",  "写字 · 听写 · 作业", "宝盖头下面与，拿起铅笔认真写"},
    {"画", "huà",  "画画 · 图画 · 画家", "田字装在画框里，画幅漂亮画"},
    {"唱", "chàng","唱歌 · 合唱 · 演唱", "口字旁加昌，开开心心大声唱"},
    {"跳", "tiào", "跳高 · 跳绳 · 跳舞", "足字旁，抬起小脚丫蹦蹦跳跳"},
    {"跑", "pǎo",  "跑步 · 快跑 · 赛跑", "足字旁加包，迈开步子向前跑"},
    {"走", "zǒu",  "走路 · 走开 · 行走", "土字下面迈步子，稳稳当当走"},
    {"坐", "zuò",  "坐下 · 请坐 · 坐车", "两个人坐在土堆上休息"},
    {"立", "lì",   "起立 · 站立 · 立刻", "像一个人稳稳站在平地上"},
    {"吃", "chī",  "吃饭 · 好吃 · 吃瓜", "口字旁加乞，大口吃饭身体棒"},
    {"喝", "hē",   "喝水 · 喝奶 · 好喝", "口字旁加曷，口渴了要多喝水"},
    {"睡", "shuì", "睡觉 · 午睡 · 睡衣", "目字旁加垂，眼皮垂下来睡觉啦"},
    {"刷", "shuā", "刷牙 · 牙刷 · 粉刷", "早晚认真刷刷牙，赶走小虫子"},
    {"牙", "yá",   "刷牙 · 牙齿 · 月牙", "洁白整齐的小牙齿，咬东西真棒"},
    {"洗", "xǐ",   "洗手 · 洗脸 · 洗澡", "三点水加先，饭前便后先洗手"},
    {"书", "shū",  "看书 · 书包 · 图书", "打开一本本有趣的故事书"},
    {"本", "běn",  "本子 · 书本 · 课本", "木字底下加一横，是树根也是书本"},
    {"笔", "bǐ",   "铅笔 · 画笔 · 毛笔", "竹字头下面毛，古人用竹毛做笔"},
    {"学", "xué",  "学习 · 上学 · 同学", "戴着小帽子认真学习的小朋友"},
    {"生", "shēng","学生 · 生日 · 生长", "小草破土而出，生机勃勃长大"},
    {"好", "hǎo",  "你好 · 好人 · 好看", "女字加子，妈妈抱着宝宝真好"},
    {"爱", "ài",   "爱心 · 喜爱 · 可爱", "爪字头护着友，满满的爱心"},
    {"笑", "xiào", "笑脸 · 开心笑 · 微笑", "竹字头下面夭，弯弯眉眼笑哈哈"},
    {"开", "kāi",  "开心 · 开门 · 开花", "双手推开门闩，每天都要开心"},
    {"心", "xīn",  "开心 · 爱心 · 小心", "弯钩配三点，扑通扑通跳的小心脏"},
    {"家", "jiā",  "回家 · 大家 · 家庭", "宝盖头下面豕，温暖幸福的家"},
    {"门", "mén",  "开门 · 门口 · 大门", "两扇左右打开的门板"},
    {"灯", "dēng", "台灯 · 灯光 · 红灯", "火字旁加丁，夜晚照亮房间的小灯"},
    {"车", "chē",  "汽车 · 火车 · 自行车", "两横一竖像车轮和车轴，滴答开"},
    {"船", "chuán","小船 · 轮船 · 帆船", "舟字旁，摇摇晃晃漂在水面上"},
    {"星", "xīng", "星星 · 五星 · 星空", "日字下面生，夜空一闪一闪亮晶晶"}
};

#define HANZI_BANK_COUNT ((int)(sizeof(g_hanzi_bank) / sizeof(g_hanzi_bank[0])))

typedef struct {
    int stars;
    int streak;
    char last_date[16];     /* YYYY-MM-DD */
    int hanzi_today;
    char mastered[2048];      /* 逗号分隔已掌握汉字 */
    char review[512];         /* 逗号分隔待复习汉字 */
    char mastered_en[1024];   /* 逗号分隔已掌握英语单词 */
    char mastered_poem[1024]; /* 逗号分隔已掌握古诗标题 */
} StudyLedger;

static void get_bj_now(struct tm *out_tm)
{
    time_t now = time(NULL);
    /* 读取 launcher 同步的北京时间偏移（若有） */
    FILE *tf = fopen("/tmp/bj_time_offset", "r");
    if (tf) {
        long off = 0;
        if (fscanf(tf, "%ld", &off) == 1) {
            time_t bj = now + off;
            gmtime_r(&bj, out_tm);
            fclose(tf);
            return;
        }
        fclose(tf);
    }
    localtime_r(&now, out_tm);
}

static void get_today_str(char *buf, size_t sz)
{
    struct tm tmv;
    get_bj_now(&tmv);
    snprintf(buf, sz, "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
}

static void get_yesterday_str(char *buf, size_t sz)
{
    time_t now = time(NULL);
    FILE *tf = fopen("/tmp/bj_time_offset", "r");
    if (tf) {
        long off = 0;
        if (fscanf(tf, "%ld", &off) == 1) {
            time_t bj = now + off - 86400;
            struct tm tmv;
            gmtime_r(&bj, &tmv);
            snprintf(buf, sz, "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
            fclose(tf);
            return;
        }
        fclose(tf);
    }
    time_t yest = now - 86400;
    struct tm tmv;
    localtime_r(&yest, &tmv);
    snprintf(buf, sz, "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
}

static bool csv_contains(const char *csv, const char *token)
{
    if (!csv || !csv[0] || !token || !token[0]) return false;
    size_t tlen = strlen(token);
    const char *p = csv;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t clen = comma ? (size_t)(comma - p) : strlen(p);
        if (clen == tlen && memcmp(p, token, tlen) == 0) return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

static int csv_count(const char *csv)
{
    if (!csv || !csv[0]) return 0;
    int c = 0;
    const char *p = csv;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t clen = comma ? (size_t)(comma - p) : strlen(p);
        if (clen > 0) c++;
        if (!comma) break;
        p = comma + 1;
    }
    return c;
}

static void csv_add(char *csv, size_t sz, const char *token)
{
    if (!token || !token[0] || csv_contains(csv, token)) return;
    size_t cur = strlen(csv);
    size_t tlen = strlen(token);
    if (cur + tlen + 2 >= sz) return;
    if (cur > 0) {
        csv[cur++] = ',';
    }
    memcpy(csv + cur, token, tlen);
    csv[cur + tlen] = '\0';
}

static void csv_remove(char *csv, size_t csv_sz, const char *token)
{
    if (!csv || !csv[0] || !token || !token[0] || csv_sz == 0) return;
    char tmp[2048] = {0};
    size_t tlen = strlen(token);
    const char *p = csv;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t clen = comma ? (size_t)(comma - p) : strlen(p);
        if (clen > 0 && !(clen == tlen && memcmp(p, token, tlen) == 0)) {
            if (tmp[0]) strncat(tmp, ",", sizeof(tmp) - strlen(tmp) - 1);
            size_t cur = strlen(tmp);
            if (cur + clen < sizeof(tmp) - 1) {
                memcpy(tmp + cur, p, clen);
                tmp[cur + clen] = '\0';
            }
        }
        if (!comma) break;
        p = comma + 1;
    }
    snprintf(csv, csv_sz, "%s", tmp);
}

static bool csv_first(const char *csv, char *out, size_t out_sz)
{
    if (!csv || !csv[0]) return false;
    const char *comma = strchr(csv, ',');
    size_t clen = comma ? (size_t)(comma - csv) : strlen(csv);
    if (clen == 0) return false;
    if (clen >= out_sz) clen = out_sz - 1;
    memcpy(out, csv, clen);
    out[clen] = '\0';
    return true;
}

static void ledger_load(StudyLedger *l)
{
    memset(l, 0, sizeof(*l));
    FILE *f = fopen(LEDGER_PATH, "r");
    if (f) {
        char line[2300];
        while (fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            if (strncmp(line, "stars=", 6) == 0) l->stars = atoi(line + 6);
            else if (strncmp(line, "streak=", 7) == 0) l->streak = atoi(line + 7);
            else if (strncmp(line, "last_date=", 10) == 0) snprintf(l->last_date, sizeof(l->last_date), "%s", line + 10);
            else if (strncmp(line, "hanzi_today=", 12) == 0) l->hanzi_today = atoi(line + 12);
            else if (strncmp(line, "mastered=", 9) == 0) snprintf(l->mastered, sizeof(l->mastered), "%s", line + 9);
            else if (strncmp(line, "review=", 7) == 0) snprintf(l->review, sizeof(l->review), "%s", line + 7);
            else if (strncmp(line, "mastered_en=", 12) == 0) snprintf(l->mastered_en, sizeof(l->mastered_en), "%s", line + 12);
            else if (strncmp(line, "mastered_poem=", 14) == 0) snprintf(l->mastered_poem, sizeof(l->mastered_poem), "%s", line + 14);
        }
        fclose(f);
    }

    /* 跨天自动重置今日待办计数 */
    char today[16];
    get_today_str(today, sizeof(today));
    if (l->last_date[0] && strcmp(l->last_date, today) != 0) {
        l->hanzi_today = 0;
    }
}

static void ledger_touch_checkin(StudyLedger *l)
{
    char today[16], yest[16];
    get_today_str(today, sizeof(today));
    get_yesterday_str(yest, sizeof(yest));

    if (strcmp(l->last_date, today) != 0) {
        if (strcmp(l->last_date, yest) == 0) {
            l->streak++;
        } else {
            l->streak = 1;
        }
        snprintf(l->last_date, sizeof(l->last_date), "%s", today);
    } else if (l->streak <= 0) {
        l->streak = 1;
    }
}

static void ledger_save(const StudyLedger *l)
{
    FILE *f = fopen(LEDGER_TMP, "w");
    if (!f) return;
    fprintf(f, "stars=%d\n", l->stars);
    fprintf(f, "streak=%d\n", l->streak);
    fprintf(f, "last_date=%s\n", l->last_date);
    fprintf(f, "hanzi_today=%d\n", l->hanzi_today);
    fprintf(f, "mastered=%s\n", l->mastered);
    fprintf(f, "review=%s\n", l->review);
    fprintf(f, "mastered_en=%s\n", l->mastered_en);
    fprintf(f, "mastered_poem=%s\n", l->mastered_poem);
    fflush(f);
    fclose(f);
    rename(LEDGER_TMP, LEDGER_PATH);
}

/* Lite 每日免费试吃：独立配额文件，不改动既有学习账本格式。
 * 只有「出卡」动作扣次（next/空/show），同一张卡的追问、答题、掌握不再扣。
 * 返回剩余次数；跨天自动清零。 */
static int study_trial_left(void)
{
    char date[16] = {0};
    int cnt = 0;
    FILE *f = fopen(TRIAL_PATH, "r");
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            if (strncmp(line, "date=", 5) == 0) snprintf(date, sizeof(date), "%s", line + 5);
            else if (strncmp(line, "cnt=", 4) == 0) cnt = atoi(line + 4);
        }
        fclose(f);
    }
    char today[16];
    get_today_str(today, sizeof(today));
    if (strcmp(date, today) != 0) return TRIAL_PER_DAY;
    int left = TRIAL_PER_DAY - cnt;
    return left > 0 ? left : 0;
}

/* 尝试消耗一次试吃；成功返回 true 并更新剩余次数 */
static bool study_trial_consume(int *left_out)
{
    int left = study_trial_left();
    if (left <= 0) {
        if (left_out) *left_out = 0;
        return false;
    }
    char today[16];
    get_today_str(today, sizeof(today));
    int used = TRIAL_PER_DAY - left + 1;
    FILE *f = fopen(TRIAL_PATH, "w");
    if (f) {
        fprintf(f, "date=%s\ncnt=%d\n", today, used);
        fclose(f);
    }
    if (left_out) *left_out = TRIAL_PER_DAY - used;
    return true;
}

/* 非 Pro 时的门控：出卡消耗试吃，其他动作放行以便完整体验一张卡 */
static bool study_trial_allow(const char *action, char *out, size_t out_sz)
{
    if (zb_is_pro_activated()) return true;
    bool is_draw = (!action || !action[0] ||
                    strcmp(action, "next") == 0 || strcmp(action, "show") == 0);
    if (!is_draw) return true;
    int left = 0;
    if (study_trial_consume(&left)) return true;
    snprintf(out, out_sz,
             "今日 %d 次免费学习体验已用完。Pro 版 19.9 元一机一码永久解锁全套学习卡、学习账本与家长工作台学习页，请到手机工作台「激活 Pro」扫码获取，含售后与后续更新。",
             TRIAL_PER_DAY);
    return false;
}

static const HanziItem *find_in_bank(const char *ch)
{
    if (!ch || !ch[0]) return NULL;
    for (int i = 0; i < HANZI_BANK_COUNT; i++) {
        if (strcmp(g_hanzi_bank[i].ch, ch) == 0) {
            return &g_hanzi_bank[i];
        }
    }
    return NULL;
}

static void en_safe_copy(char *dst, size_t dst_sz, const char *src);

/* 统计识字池（119 内置 + 自定义去重，自定义与内置同字只算一次）与真实已掌握数 */
static void hanzi_trim(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = '\0';
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static void hanzi_pool_stats(const StudyLedger *l, int *out_mastered, int *out_total)
{
    static char seen[200][16];
    int custom_cnt = 0;
    FILE *f = fopen("/mnt/udisk/custom_hanzi.txt", "r");
    if (f) {
        char line[2048];
        while (fgets(line, sizeof(line), f) && custom_cnt < 200) {
            if ((unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
                memmove(line, line + 3, strlen(line + 3) + 1);
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            hanzi_trim(line);
            if (!line[0] || line[0] == '#') continue;
            char *bar = strchr(line, '|');
            if (!bar) continue;
            *bar = '\0';
            char ch[16];
            en_safe_copy(ch, sizeof(ch), line);
            hanzi_trim(ch);
            if (!ch[0]) continue;
            bool dup = false;
            for (int i = 0; i < custom_cnt; i++) {
                if (strcmp(seen[i], ch) == 0) { dup = true; break; }
            }
            if (dup) continue;
            snprintf(seen[custom_cnt], sizeof(seen[custom_cnt]), "%s", ch);
            custom_cnt++;
        }
        fclose(f);
    }
    int extra = 0;
    for (int i = 0; i < custom_cnt; i++) {
        if (!find_in_bank(seen[i])) extra++;
    }
    int total = HANZI_BANK_COUNT + extra;
    int mastered = 0;
    const char *p = l ? l->mastered : "";
    while (p && *p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char tok[16];
        if (len > 0) {
            if (len >= sizeof(tok)) len = sizeof(tok) - 1;
            memcpy(tok, p, len);
            tok[len] = '\0';
            hanzi_trim(tok);
            if (tok[0]) {
                bool in_pool = find_in_bank(tok) != NULL;
                if (!in_pool) {
                    for (int i = 0; i < custom_cnt; i++) {
                        if (strcmp(seen[i], tok) == 0) { in_pool = true; break; }
                    }
                }
                if (in_pool) mastered++;
            }
        }
        if (!comma) break;
        p = comma + 1;
    }
    if (out_mastered) *out_mastered = mastered;
    if (out_total) *out_total = total;
}

typedef struct {
    char ch[16];
    char pinyin[48];
    char words[128];
    char hint[192];
} CustomHanziBuf;

/* 从家长工作台自定义字库 (/mnt/udisk/custom_hanzi.txt: 字|拼音|组词|提示) 查找指定字或下一个未掌握字 */
static bool load_custom_hanzi(const char *target_ch, const char *mastered_csv, CustomHanziBuf *out)
{
    FILE *f = fopen("/mnt/udisk/custom_hanzi.txt", "r");
    if (!f) return false;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        if ((unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
            memmove(line, line + 3, strlen(line + 3) + 1);
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        hanzi_trim(line);
        if (line[0] == '\0' || line[0] == '#') continue;
        char c[16] = {0}, py[48] = {0}, wd[128] = {0}, ht[192] = {0};
        char *p1 = strchr(line, '|');
        if (!p1) continue;
        *p1 = '\0';
        hanzi_trim(line);
        en_safe_copy(c, sizeof(c), line);
        if (c[0] == '\0') continue;
        if (target_ch && target_ch[0]) {
            if (strcmp(c, target_ch) != 0) continue;
        } else {
            if (csv_contains(mastered_csv, c)) continue;
        }
        char *rest = p1 + 1;
        char *p2 = strchr(rest, '|');
        if (p2) {
            *p2 = '\0';
            hanzi_trim(rest);
            en_safe_copy(py, sizeof(py), rest);
            char *rest2 = p2 + 1;
            char *p3 = strchr(rest2, '|');
            if (p3) {
                *p3 = '\0';
                hanzi_trim(rest2);
                en_safe_copy(wd, sizeof(wd), rest2);
                en_safe_copy(ht, sizeof(ht), p3 + 1);
            } else {
                hanzi_trim(rest2);
                en_safe_copy(wd, sizeof(wd), rest2);
            }
        } else {
            hanzi_trim(rest);
            en_safe_copy(py, sizeof(py), rest);
        }
        en_safe_copy(out->ch, sizeof(out->ch), c);
        en_safe_copy(out->pinyin, sizeof(out->pinyin), py);
        en_safe_copy(out->words, sizeof(out->words), wd);
        en_safe_copy(out->hint, sizeof(out->hint), ht[0] ? ht : "爸爸妈妈定制的专属识字卡");
        fclose(f);
        return true;
    }
    fclose(f);
    return false;
}

static void json_escape(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;
    if (!src) { dst[0] = '\0'; return; }
    for (size_t i = 0; src[i] && j + 2 < dst_sz; i++) {
        char c = src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            dst[j++] = ' ';
        } else {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

static void write_card_json(const char *json_str)
{
    FILE *f = fopen(CARD_TMP, "w");
    if (!f) return;
    fputs(json_str, f);
    fclose(f);
    rename(CARD_TMP, CARD_PATH);
}

/* ==================== 投屏交接单（工作台/学习中心 → sair 首次工具调用） ==================== */
#define HANDOFF_PATH "/tmp/study_handoff.json"
static int g_study_from_hub = 0;
static long g_study_from_hub_ts = 0;

static bool json_get_string(const char *json, const char *key, char *out, size_t out_sz)
{
    if (!json || !key || !out || out_sz == 0) return false;
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return false;
    p++;
    size_t j = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            char c = *p++;
            if (c == 'n' || c == 'r' || c == 't') c = ' ';
            if (c == 'u' && p[0] && p[1] && p[2] && p[3]) {
                unsigned int cp = 0;
                for (int k = 0; k < 4; k++) {
                    char h = p[k];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned int)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned int)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned int)(h - 'A' + 10);
                }
                p += 4;
                if (cp < 0x80) { if (j + 1 < out_sz) out[j++] = (char)cp; }
                else if (cp < 0x800) {
                    if (j + 2 < out_sz) { out[j++] = (char)(0xC0 | (cp >> 6)); out[j++] = (char)(0x80 | (cp & 0x3F)); }
                } else {
                    if (j + 3 < out_sz) { out[j++] = (char)(0xE0 | (cp >> 12)); out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[j++] = (char)(0x80 | (cp & 0x3F)); }
                }
            } else if (j + 1 < out_sz) {
                out[j++] = c;
            }
        } else if (j + 1 < out_sz) {
            out[j++] = *p++;
        } else {
            break;
        }
    }
    out[j] = '\0';
    return true;
}

static bool json_get_int(const char *json, const char *key, int *out)
{
    if (!json || !key || !out) return false;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!(*p == '-' || (*p >= '0' && *p <= '9'))) return false;
    *out = atoi(p);
    return true;
}

static bool study_handoff_read(const char *mode, char *buf, size_t sz)
{
    if (!buf || sz == 0) return false;
    buf[0] = '\0';
    struct stat st;
    if (stat(HANDOFF_PATH, &st) != 0) return false;
    if (time(NULL) - st.st_mtime > 90) {
        unlink(HANDOFF_PATH);
        return false;
    }
    FILE *f = fopen(HANDOFF_PATH, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    char h_mode[24] = {0};
    if (!json_get_string(buf, "mode", h_mode, sizeof(h_mode))) return false;
    return strcmp(h_mode, mode) == 0;
}

static void study_handoff_drop(void)
{
    unlink(HANDOFF_PATH);
}

static void study_from_hub_update(const char *handoff)
{
    if (!handoff || !handoff[0]) return;
    int fh = 0;
    json_get_int(handoff, "from_hub", &fh);
    g_study_from_hub = fh ? 1 : 0;
    g_study_from_hub_ts = (long)time(NULL);
}

static int study_from_hub_flag(void)
{
    if (g_study_from_hub && time(NULL) - g_study_from_hub_ts > 300) g_study_from_hub = 0;
    return g_study_from_hub;
}

static void study_from_hub_clear(void)
{
    g_study_from_hub = 0;
    g_study_from_hub_ts = 0;
}

int study_hanzi_exec(const char *action, const char *ch, const char *pinyin,
                     const char *words, const char *hint, int quiz,
                     char *out, size_t out_sz)
{
    StudyLedger l;
    StudyProfile prof;
    ledger_load(&l);
    profile_load(&prof);
    long ts = (long)time(NULL);
    int mastered_cnt = 0, hanzi_total = HANZI_BANK_COUNT;
    hanzi_pool_stats(&l, &mastered_cnt, &hanzi_total);

    char handoff[2560] = {0};
    bool has_ho = study_handoff_read("hanzi", handoff, sizeof(handoff));
    if (has_ho) study_from_hub_update(handoff);

    if ((!action || strcmp(action, "close") != 0) && !study_trial_allow(action, out, out_sz)) {
        return 0;
    }

    if (!action || !action[0] || strcmp(action, "next") == 0) {
        const HanziItem *pick = NULL;
        CustomHanziBuf custom_buf;
        HanziItem custom_item;
        bool is_review = false;
        char rev_ch[16] = {0};
        bool used_ho = false;

        /* 0. 工作台/学习中心投屏交接：首次 next 必须显示刚选中的字 */
        if (has_ho) {
            char hc[16] = {0}, hp[48] = {0}, hw[128] = {0}, hh[192] = {0};
            json_get_string(handoff, "char", hc, sizeof(hc));
            json_get_string(handoff, "pinyin", hp, sizeof(hp));
            json_get_string(handoff, "words", hw, sizeof(hw));
            json_get_string(handoff, "hint", hh, sizeof(hh));
            int hq = 0;
            if (json_get_int(handoff, "quiz", &hq) && hq) quiz = 1;
            study_handoff_drop();
            has_ho = false;
            if (hc[0]) {
                snprintf(custom_buf.ch, sizeof(custom_buf.ch), "%s", hc);
                snprintf(custom_buf.pinyin, sizeof(custom_buf.pinyin), "%s", hp);
                snprintf(custom_buf.words, sizeof(custom_buf.words), "%s", hw);
                snprintf(custom_buf.hint, sizeof(custom_buf.hint), "%s", hh);
                custom_item.ch = custom_buf.ch;
                custom_item.pinyin = custom_buf.pinyin;
                custom_item.words = custom_buf.words;
                custom_item.hint = custom_buf.hint;
                pick = &custom_item;
                used_ho = true;
            }
        }
        /* 1. 优先教家长在工作台里新加的自定义汉字 */
        if (!pick && load_custom_hanzi(NULL, l.mastered, &custom_buf)) {
            custom_item.ch = custom_buf.ch;
            custom_item.pinyin = custom_buf.pinyin;
            custom_item.words = custom_buf.words;
            custom_item.hint = custom_buf.hint;
            pick = &custom_item;
        }
        /* 2. 其次复习待巩固汉字 */
        if (!pick && csv_first(l.review, rev_ch, sizeof(rev_ch))) {
            if (load_custom_hanzi(rev_ch, "", &custom_buf)) {
                custom_item.ch = custom_buf.ch;
                custom_item.pinyin = custom_buf.pinyin;
                custom_item.words = custom_buf.words;
                custom_item.hint = custom_buf.hint;
                pick = &custom_item;
            } else {
                pick = find_in_bank(rev_ch);
            }
            is_review = true;
        }
        /* 2. 否则按小学一年级字库顺序挑下一个未掌握的字 */
        if (!pick) {
            for (int i = 0; i < HANZI_BANK_COUNT; i++) {
                if (!csv_contains(l.mastered, g_hanzi_bank[i].ch)) {
                    pick = &g_hanzi_bank[i];
                    break;
                }
            }
        }
        /* 3. 如果 120 字全部掌握，随机挑一个复习 */
        if (!pick) {
            pick = &g_hanzi_bank[ts % HANZI_BANK_COUNT];
            is_review = true;
        }

        char jbuf[1024];
        char e_ch[32], e_py[64], e_wd[160], e_ht[256];
        json_escape(pick->ch, e_ch, sizeof(e_ch));
        json_escape(pick->pinyin, e_py, sizeof(e_py));
        json_escape(pick->words, e_wd, sizeof(e_wd));
        json_escape(pick->hint, e_ht, sizeof(e_ht));
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"hanzi\",\"from_hub\":%d,\"ts\":%ld,\"char\":\"%s\",\"pinyin\":\"%s\","
                 "\"words\":\"%s\",\"hint\":\"%s\",\"quiz\":%d,\"stars\":%d,"
                 "\"mastered\":%d,\"total\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, e_ch, e_py, e_wd, e_ht, quiz ? 1 : 0, l.stars,
                 mastered_cnt, hanzi_total, l.streak);
        write_card_json(jbuf);

        (void)used_ho;
        snprintf(out, out_sz,
                 "已在屏幕米字格展示%s汉字「%s」(拼音:%s, 组词:%s, 字理:%s)。"
                 "当前已掌握%d/%d字, 金星%d颗。请用生动有趣的话教%s认这个字并引导跟读或造句。",
                 is_review ? "复习" : "新", pick->ch, pick->pinyin,
                 pick->words, pick->hint, mastered_cnt, hanzi_total, l.stars, prof.child_name);
        PLOG_I("STUDY", "hanzi next -> %s (quiz=%d)", pick->ch, quiz);
        return 0;
    }

    if (strcmp(action, "show") == 0) {
        char ho_ch[16] = {0};
        bool used_ho_show = false;
        if (has_ho) {
            json_get_string(handoff, "char", ho_ch, sizeof(ho_ch));
            int hq = 0;
            if (json_get_int(handoff, "quiz", &hq) && hq) quiz = 1;
            study_handoff_drop();
            has_ho = false;
            used_ho_show = true;
        }
        if ((!ch || !ch[0]) && ho_ch[0]) ch = ho_ch;
        if (!ch || !ch[0]) {
            snprintf(out, out_sz, "missing char parameter");
            return -1;
        }
        CustomHanziBuf custom_buf;
        HanziItem custom_item;
        const HanziItem *item = NULL;
        if (used_ho_show && ho_ch[0] && strcmp(ho_ch, ch) == 0) {
            char hp[48] = {0}, hw[128] = {0}, hh[192] = {0};
            json_get_string(handoff, "pinyin", hp, sizeof(hp));
            json_get_string(handoff, "words", hw, sizeof(hw));
            json_get_string(handoff, "hint", hh, sizeof(hh));
            snprintf(custom_buf.ch, sizeof(custom_buf.ch), "%s", ch);
            snprintf(custom_buf.pinyin, sizeof(custom_buf.pinyin), "%s", hp);
            snprintf(custom_buf.words, sizeof(custom_buf.words), "%s", hw);
            snprintf(custom_buf.hint, sizeof(custom_buf.hint), "%s", hh);
            custom_item.ch = custom_buf.ch;
            custom_item.pinyin = hp[0] ? custom_buf.pinyin : "";
            custom_item.words = hw[0] ? custom_buf.words : "";
            custom_item.hint = hh[0] ? custom_buf.hint : "";
            item = &custom_item;
        }
        if (!item) {
            if (load_custom_hanzi(ch, "", &custom_buf)) {
                custom_item.ch = custom_buf.ch;
                custom_item.pinyin = custom_buf.pinyin;
                custom_item.words = custom_buf.words;
                custom_item.hint = custom_buf.hint;
                item = &custom_item;
            } else {
                item = find_in_bank(ch);
            }
        }
        char def_ht[96];
        snprintf(def_ht, sizeof(def_ht), "跟着%s一起大声读出来", prof.bot_name);
        const char *use_py = (pinyin && pinyin[0]) ? pinyin : (item ? item->pinyin : "");
        const char *use_wd = (words && words[0]) ? words : (item ? item->words : "");
        const char *use_ht = (hint && hint[0]) ? hint : ((item && item->hint[0]) ? item->hint : def_ht);

        char jbuf[1024];
        char e_ch[32], e_py[64], e_wd[160], e_ht[256];
        json_escape(ch, e_ch, sizeof(e_ch));
        json_escape(use_py, e_py, sizeof(e_py));
        json_escape(use_wd, e_wd, sizeof(e_wd));
        json_escape(use_ht, e_ht, sizeof(e_ht));
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"hanzi\",\"from_hub\":%d,\"ts\":%ld,\"char\":\"%s\",\"pinyin\":\"%s\","
                 "\"words\":\"%s\",\"hint\":\"%s\",\"quiz\":%d,\"stars\":%d,"
                 "\"mastered\":%d,\"total\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, e_ch, e_py, e_wd, e_ht, quiz ? 1 : 0, l.stars,
                 mastered_cnt, hanzi_total, l.streak);
        write_card_json(jbuf);

        if (quiz) {
            snprintf(out, out_sz,
                     "已在屏幕出考题「%s」（已隐藏拼音）。请让%s看屏幕大声读出这个字！",
                     ch, prof.child_name);
        } else {
            snprintf(out, out_sz,
                     "已在屏幕米字格展示「%s」(拼音:%s, 组词:%s, 字理:%s)。请用生动有趣的话教%s认这个字并引导跟读或造句。",
                     ch, use_py, use_wd, use_ht, prof.child_name);
        }
        PLOG_I("STUDY", "hanzi show -> %s (quiz=%d)", ch, quiz);
        return 0;
    }

    if (strcmp(action, "master") == 0) {
        if (!ch || !ch[0]) {
            snprintf(out, out_sz, "missing char to master");
            return -1;
        }
        if (csv_contains(l.mastered, ch)) {
            snprintf(out, out_sz,
                     "「%s」字已经掌握过啦，不重复奖励金星，现在累计%d颗金星。"
                     "可继续调用 self.study.hanzi(action=\"next\") 学下一个新字，或 action=\"close\" 退出。",
                     ch, l.stars);
            return 0;
        }
        csv_add(l.mastered, sizeof(l.mastered), ch);
        csv_remove(l.review, sizeof(l.review), ch);
        l.stars++;
        l.hanzi_today++;
        ledger_touch_checkin(&l);
        ledger_save(&l);
        hanzi_pool_stats(&l, &mastered_cnt, &hanzi_total);

        char jbuf[512];
        char e_ch[32];
        json_escape(ch, e_ch, sizeof(e_ch));
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"reward\",\"from_hub\":%d,\"ts\":%ld,\"title\":\"太棒啦！\","
                 "\"sub\":\"掌握「%s」字  +1 颗金星\",\"stars\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, e_ch, l.stars, l.streak);
        write_card_json(jbuf);

        snprintf(out, out_sz,
                 "【请立刻大声读出结果页】太棒啦！掌握了「%s」字，奖励1颗金星，现在累计%d颗金星啦！"
                 "读完后必须热情问%s：“还要继续学下一个新字吗？”"
                 "若%s说要/继续，立刻调用 self.study.hanzi(action=\"next\")；若说不要/不玩了，调用 self.study.hanzi(action=\"close\") 退出！",
                 ch, l.stars, prof.child_name, prof.child_name);
        PLOG_I("STUDY", "hanzi master -> %s, stars=%d, mastered=%d", ch, l.stars, mastered_cnt);
        return 0;
    }

    if (strcmp(action, "review") == 0) {
        if (ch && ch[0]) {
            csv_add(l.review, sizeof(l.review), ch);
            ledger_save(&l);
        }
        snprintf(out, out_sz,
                 "已将「%s」加入待复习本，下次识字优先复习。请温柔鼓励%s没关系，多看两遍就会啦。",
                 (ch && ch[0]) ? ch : "这个字", prof.child_name);
        return 0;
    }

    if (strcmp(action, "status") == 0) {
        snprintf(out, out_sz,
                 "学习账本：已掌握%d/%d个小学必学汉字，累计%d颗金星，连续打卡%d天。"
                 "今日识字：%d个。待复习：%s。",
                 mastered_cnt, hanzi_total, l.stars, l.streak,
                 l.hanzi_today,
                 l.review[0] ? l.review : "无");
        return 0;
    }

    if (strcmp(action, "close") == 0) {
        write_card_json("{\"mode\":\"none\",\"ts\":0}\n");
        study_from_hub_clear();
        study_handoff_drop();
        snprintf(out, out_sz, "已关闭学习卡片，回到待机时钟。");
        return 0;
    }

    snprintf(out, out_sz, "unknown study action: %s", action);
    return -1;
}

typedef struct {
    char ops[16];
    int min_num;
    int max_num;
} MathCfg;

static void math_cfg_load(MathCfg *cfg) {
    strcpy(cfg->ops, "+,-");
    cfg->min_num = 1;
    cfg->max_num = 20;
    FILE *f = fopen("/var/upgrade/math_cfg.conf", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        size_t len = strlen(v);
        while (len > 0 && (v[len - 1] == '\n' || v[len - 1] == '\r' || v[len - 1] == ' ')) v[--len] = '\0';
        if (strcmp(k, "ops") == 0 && v[0]) {
            snprintf(cfg->ops, sizeof(cfg->ops), "%s", v);
        } else if (strcmp(k, "min_num") == 0) {
            int mn = atoi(v);
            if (mn >= 0 && mn <= 999) cfg->min_num = mn;
        } else if (strcmp(k, "max_num") == 0) {
            int mx = atoi(v);
            if (mx >= 1 && mx <= 999) cfg->max_num = mx;
        }
    }
    fclose(f);
    if (cfg->min_num > cfg->max_num) cfg->min_num = cfg->max_num;
}

static char normalize_math_op(const char *op, char fallback) {
    if (!op || !op[0]) return fallback;
    if (op[0] == '+' || op[0] == '-' || op[0] == '*' || op[0] == '/') return op[0];
    if (strstr(op, "×") || strstr(op, "x") || strstr(op, "X") || strstr(op, "乘")) return '*';
    if (strstr(op, "÷") || strstr(op, "除")) return '/';
    return fallback;
}

static const char *math_op_spoken(char op) {
    switch (op) {
        case '-': return "减";
        case '*': return "乘以";
        case '/': return "除以";
        default:  return "加";
    }
}

static int math_calc_ans(int a, int b, char op) {
    switch (op) {
        case '-': return a - b;
        case '*': return a * b;
        case '/': return (b > 0) ? (a / b) : 0;
        default:  return a + b;
    }
}

static unsigned int g_math_rng = 0;
static int math_rand_range(int lo, int hi) {
    if (hi <= lo) return lo;
    if (g_math_rng == 0) g_math_rng = (unsigned int)time(NULL) ^ 0x9E3779B9u;
    g_math_rng = g_math_rng * 1664525u + 1013904223u;
    return lo + (int)((g_math_rng >> 8) % (unsigned int)(hi - lo + 1));
}

static int g_math_last_a = 8, g_math_last_b = 5;
/* 奖励幂等保护：同一道题/同一首诗/同一个单词不重复加星 */
static int g_math_reward_a = -1, g_math_reward_b = -1;
static char g_math_reward_op = 0;
static char g_poem_reward_title[64] = {0};
static char g_en_reward_word[48] = {0};
static char g_math_last_op = '+';

static void math_pick_from_cfg(const MathCfg *cfg, int *oa, int *ob, char *oop) {
    char avail[4];
    int navail = 0;
    if (strchr(cfg->ops, '+')) avail[navail++] = '+';
    if (strchr(cfg->ops, '-')) avail[navail++] = '-';
    if (strchr(cfg->ops, '*')) avail[navail++] = '*';
    if (strchr(cfg->ops, '/')) avail[navail++] = '/';
    if (navail == 0) { avail[0] = '+'; avail[1] = '-'; navail = 2; }

    int lo = cfg->min_num;
    int hi = cfg->max_num;
    if (hi < 1) hi = 1;
    if (lo > hi) lo = hi;

    for (int tries = 0; tries < 12; tries++) {
        char op = avail[math_rand_range(0, navail - 1)];
        int a = 1, b = 1;
        if (op == '+') {
            /* 严格保证「hi 以内加法」满足 a + b <= hi（如 10 以内加法不会出 8+9=17） */
            if (lo * 2 <= hi) {
                int sum = math_rand_range(lo * 2, hi);
                int a_lo = (sum - hi > lo) ? (sum - hi) : lo;
                int a_hi = (sum - lo < hi) ? (sum - lo) : hi;
                if (a_hi < a_lo) a_hi = a_lo;
                a = math_rand_range(a_lo, a_hi);
                b = sum - a;
            } else {
                a = math_rand_range(lo, hi);
                int b_hi = (hi > a) ? (hi - a) : 0;
                b = math_rand_range(0, b_hi);
            }
        } else if (op == '-') {
            a = math_rand_range(lo, hi);
            b = math_rand_range(lo, a);
        } else if (op == '*') {
            int mul_hi = (hi > 20) ? 12 : hi;
            int mul_lo = (lo < 1) ? 1 : ((lo > mul_hi) ? mul_hi : lo);
            a = math_rand_range(mul_lo, mul_hi);
            b = math_rand_range(mul_lo, mul_hi);
        } else { /* '/' 保证整除 */
            int div_hi = (hi > 20) ? 12 : hi;
            if (div_hi < 2) div_hi = 2;
            int q_lo = (lo < 1) ? 1 : ((lo > div_hi) ? 1 : lo);
            b = math_rand_range(1, div_hi);
            int max_q = (hi >= b) ? (hi / b) : 1;
            if (max_q > div_hi) max_q = div_hi;
            if (max_q < 1) max_q = 1;
            if (q_lo > max_q) q_lo = 1;
            int q = math_rand_range(q_lo, max_q);
            a = b * q;
        }
        if (a != g_math_last_a || b != g_math_last_b || op != g_math_last_op || tries == 11) {
            *oa = a; *ob = b; *oop = op;
            return;
        }
    }
}

int study_math_exec(const char *action, int a, int b, const char *op, int hint,
                    char *out, size_t out_sz)
{
    StudyLedger l;
    StudyProfile prof;
    MathCfg cfg;
    ledger_load(&l);
    profile_load(&prof);
    math_cfg_load(&cfg);
    long ts = (long)time(NULL);
    char handoff[2560] = {0};
    bool has_ho = study_handoff_read("math", handoff, sizeof(handoff));
    if (has_ho) study_from_hub_update(handoff);

    if (action && strcmp(action, "close") == 0) {
        write_card_json("{\"mode\":\"none\",\"ts\":0}\n");
        study_from_hub_clear();
        study_handoff_drop();
        snprintf(out, out_sz, "已关闭数学卡片，回到待机时钟。");
        return 0;
    }
    if (!study_trial_allow(action, out, out_sz)) {
        return 0;
    }

    if (!action || !action[0] || strcmp(action, "next") == 0) {
        char use_op = 0;
        int card_hint = hint ? 1 : 0;
        bool used_ho = false;
        /* 工作台/学习中心投屏交接：首次 next 必须出刚选中的题目（含自定义题） */
        if (has_ho) {
            int ha = -1, hb = -1, hhint = 0;
            char hop[8] = {0};
            if (json_get_int(handoff, "a", &ha) && json_get_int(handoff, "b", &hb) && ha >= 0 && hb >= 0) {
                a = ha; b = hb;
                json_get_string(handoff, "op", hop, sizeof(hop));
                use_op = normalize_math_op(hop, '+');
                if (json_get_int(handoff, "hint", &hhint) && hhint) card_hint = 1;
                used_ho = true;
            }
            study_handoff_drop();
            has_ho = false;
        }
        if (!used_ho && op && op[0]) {
            use_op = normalize_math_op(op, '+');
        }
        if (used_ho) {
            /* 已按交接单出题 */
        } else if (use_op) {
            /* 用户明确指定了某类运算（如“出个乘法题”），临时按该运算出题 */
            MathCfg tmp_cfg = cfg;
            snprintf(tmp_cfg.ops, sizeof(tmp_cfg.ops), "%c", use_op);
            math_pick_from_cfg(&tmp_cfg, &a, &b, &use_op);
        } else {
            math_pick_from_cfg(&cfg, &a, &b, &use_op);
        }
        g_math_last_a = a;
        g_math_last_b = b;
        g_math_last_op = use_op;
        g_math_reward_a = -1;
        g_math_reward_b = -1;
        g_math_reward_op = 0;
        int ans = math_calc_ans(a, b, use_op);

        char jbuf[768];
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"math\",\"from_hub\":%d,\"ts\":%ld,\"a\":%d,\"b\":%d,\"op\":\"%c\","
                 "\"ans\":%d,\"hint\":%d,\"stars\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, a, b, use_op, ans, card_hint, l.stars, l.streak);
        write_card_json(jbuf);

        if (card_hint) {
            snprintf(out, out_sz,
                     "已在屏幕展示数学题：%d %s %d 等于几？（家长设定：%d以内）。请先结合屏幕上的图示给出解题提示，再温柔引导%s算出答案！",
                     a, math_op_spoken(use_op), b, cfg.max_num, prof.child_name);
        } else {
            snprintf(out, out_sz,
                     "已在屏幕展示全新数学题：%d %s %d 等于几？（家长设定：%d以内，加减法结果严格不超过%d；下一题必须继续调用 action=\"next\"，不要自行编造题）。请用欢快的语气把这道题念给%s，引导看屏幕算一算！",
                     a, math_op_spoken(use_op), b, cfg.max_num, cfg.max_num, prof.child_name);
        }
        PLOG_I("STUDY", "math next -> %d%c%d=%d (hint=%d)", a, use_op, b, ans, card_hint);
        return 0;
    }

    /* show/hint/correct：优先沿用交接单上的题目，避免自定义题被默认题替换 */
    char use_op = 0;
    if (has_ho) {
        int ha = -1, hb = -1;
        char hop[8] = {0};
        json_get_string(handoff, "op", hop, sizeof(hop));
        if (a < 0 && json_get_int(handoff, "a", &ha)) a = ha;
        if (b < 0 && json_get_int(handoff, "b", &hb)) b = hb;
        if (!op || !op[0]) use_op = normalize_math_op(hop, g_math_last_op);
        study_handoff_drop();
        has_ho = false;
    }
    if (!use_op) use_op = normalize_math_op(op, g_math_last_op);
    if (a < 0) a = g_math_last_a;
    if (b < 0) b = g_math_last_b;
    if (a > 999) a = 999;
    if (b > 999) b = 999;
    if (use_op == '-' && b > a) {
        int tmp = a; a = b; b = tmp;
    }
    if (use_op == '/' && b <= 0) b = 1;
    g_math_last_a = a;
    g_math_last_b = b;
    g_math_last_op = use_op;
    int ans = math_calc_ans(a, b, use_op);

    if (action && strcmp(action, "correct") == 0) {
        if (a == g_math_reward_a && b == g_math_reward_b && use_op == g_math_reward_op) {
            snprintf(out, out_sz,
                     "这道题 %d %s %d 已经奖励过啦，不能重复领金星（现在累计%d颗金星）。"
                     "请直接调用 self.study.math(action=\"next\") 出下一题。",
                     a, math_op_spoken(use_op), b, l.stars);
            return 0;
        }
        l.stars++;
        ledger_touch_checkin(&l);
        ledger_save(&l);
        g_math_reward_a = a;
        g_math_reward_b = b;
        g_math_reward_op = use_op;

        char disp_op = (use_op == '*') ? 'x' : use_op;
        char jbuf[512];
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"reward\",\"from_hub\":%d,\"ts\":%ld,\"title\":\"算对啦！\","
                 "\"sub\":\"%d %c %d = %d  真聪明 +1 颗金星\",\"stars\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, a, disp_op, b, ans, l.stars, l.streak);        write_card_json(jbuf);

        snprintf(out, out_sz,
                 "【请立刻大声读出结果页】算对啦！%d %s %d 等于 %d，真聪明，奖励1颗金星，现在累计%d颗金星啦！"
                 "读完后必须热情问%s：“还要继续挑战下一道数学题吗？”"
                 "若%s说要/继续，立刻调用 self.study.math(action=\"next\")；若说不要/不玩了，调用 self.study.math(action=\"close\") 退出！",
                 a, math_op_spoken(use_op), b, ans, l.stars, prof.child_name, prof.child_name);
        PLOG_I("STUDY", "math correct -> %d%c%d=%d, stars=%d", a, use_op, b, ans, l.stars);
        return 0;
    }

    int show_hint = (hint != 0) || (action && strcmp(action, "hint") == 0);
    char jbuf[768];
    snprintf(jbuf, sizeof(jbuf),
             "{\"mode\":\"math\",\"from_hub\":%d,\"ts\":%ld,\"a\":%d,\"b\":%d,\"op\":\"%c\","
             "\"ans\":%d,\"hint\":%d,\"stars\":%d,\"streak\":%d}\n",
             study_from_hub_flag(), ts, a, b, use_op, ans, show_hint ? 1 : 0, l.stars, l.streak);
    write_card_json(jbuf);

    if (use_op == '+' && a > 0 && a < 10 && a + b > 10 && b <= 10 && show_hint) {
        int borrow = 10 - a;
        int left = b - borrow;
        snprintf(out, out_sz,
                 "已在屏幕展示 %d+%d 凑十法动画提示：从%d里借%d个给%d凑成10，外面还剩%d个。请温柔引导%s说出 10+%d 等于几！",
                 a, b, b, borrow, a, left, prof.child_name, left);
    } else if (show_hint) {
        snprintf(out, out_sz,
                 "已在屏幕高亮展示 %d %s %d 的解题提示，请用浅显易懂的方式引导%s一步步算出答案。",
                 a, math_op_spoken(use_op), b, prof.child_name);
    } else {
        snprintf(out, out_sz,
                 "已在屏幕展示数学卡片：%d %s %d 等于几？请温柔出题让%s看屏幕算一算！",
                 a, math_op_spoken(use_op), b, prof.child_name);
    }
    PLOG_I("STUDY", "math %s -> %d%c%d (hint=%d)", action ? action : "show", a, use_op, b, show_hint);
    return 0;
}

typedef struct {
    const char *title;
    const char *author;
    const char *lines;    /* 4句用 '|' 分隔 */
    const char *meaning;
} PoemItem;

/* 精选 20 首幼小衔接与小学一年级必背经典古诗 */
static const PoemItem g_poem_bank[] = {
    {"咏鹅", "唐 · 骆宾王", "鹅，鹅，鹅，|曲项向天歌。|白毛浮绿水，|红掌拨清波。", "大白鹅弯着长脖子唱歌，红脚掌在水里划来划去"},
    {"静夜思", "唐 · 李白", "床前明月光，|疑是地上霜。|举头望明月，|低头思故乡。", "亮亮的月光照在床前像白霜，抬头看月亮好想家"},
    {"春晓", "唐 · 孟浩然", "春眠不觉晓，|处处闻啼鸟。|夜来风雨声，|花落知多少。", "春天睡得香，醒来听见小鸟叫，猜猜风吹落了几朵花"},
    {"悯农", "唐 · 李绅", "锄禾日当午，|汗滴禾下土。|谁知盘中餐，|粒粒皆辛苦。", "农民伯伯大太阳下种粮食，每粒米饭都要珍惜哦"},
    {"画", "唐 · 王维", "远看山有色，|近听水无声。|春去花还在，|人来鸟不惊。", "猜谜诗！山有颜色水没声音，小鸟也不怕人，原来是幅画"},
    {"登鹳雀楼", "唐 · 王之涣", "白日依山尽，|黄河入海流。|欲穷千里目，|更上一层楼。", "夕阳落山黄河奔流，想看得更远就要再爬高一层楼"},
    {"望庐山瀑布", "唐 · 李白", "日照香炉生紫烟，|遥看瀑布挂前川。|飞流直下三千尺，|疑是银河落九天。", "高高的瀑布哗啦啦飞流直下，像天上的银河落下来"},
    {"小池", "宋 · 杨万里", "泉眼无声惜细流，|树阴照水爱晴柔。|小荷才露尖尖角，|早有蜻蜓立上头。", "刚冒出尖尖角的小荷叶上，早就停着一只可爱的小蜻蜓"},
    {"池上", "唐 · 白居易", "小娃撑小艇，|偷采白莲回。|不解藏踪迹，|浮萍一道开。", "调皮小娃娃划船偷采白莲，小船把水面浮萍划开一条路"},
    {"咏柳", "唐 · 贺知章", "碧玉妆成一树高，|万条垂下绿丝绦。|不知细叶谁裁出，|二月春风似剪刀。", "柳树像绿丝带一样随风飘，原来是春风这把小剪刀剪出来的"},
    {"村居", "清 · 高鼎", "草长莺飞二月天，|拂堤杨柳醉春烟。|儿童散学归来早，|忙趁东风放纸鸢。", "春天小草长高小鸟飞，小朋友放学后开开心心放风筝"},
    {"早发白帝城", "唐 · 李白", "朝辞白帝彩云间，|千里江陵一日还。|两岸猿声啼不住，|轻舟已过万重山。", "听着山谷里小猴子的叫声，轻快的小船嗖一下就过万重山"},
    {"游子吟", "唐 · 孟郊", "慈母手中线，|游子身上衣。|临行密密缝，|意恐迟迟归。", "妈妈一针一线细心缝衣服，满满都是对宝宝最温暖的爱"},
    {"江雪", "唐 · 柳宗元", "千山鸟飞绝，|万径人踪灭。|孤舟蓑笠翁，|独钓寒江雪。", "漫天大雪静悄悄，只有一位戴斗笠的老爷爷在江边钓鱼"},
    {"草", "唐 · 白居易", "离离原上草，|一岁一枯荣。|野火烧不尽，|春风吹又生。", "小草真勇敢，冬天枯萎了，春天微风一吹又绿油油长出来"},
    {"江南", "汉乐府", "江南可采莲，|莲叶何田田。|鱼戏莲叶间，|鱼戏莲叶东。", "大大的荷叶挨在一起，调皮的小鱼在荷叶底下捉迷藏"},
    {"寻隐者不遇", "唐 · 贾岛", "松下问童子，|言师采药去。|只在此山中，|云深不知处。", "松树下问小童师父去哪了，他说就在云雾缭绕的大山里采药"},
    {"山行", "唐 · 杜牧", "远上寒山石径斜，|白云生处有人家。|停车坐爱枫林晚，|霜叶红于二月花。", "秋天的枫叶被霜染得红彤彤的，比春天的花朵还要好看"},
    {"绝句", "唐 · 杜甫", "两个黄鹂鸣翠柳，|一行白鹭上青天。|窗含西岭千秋雪，|门泊东吴万里船。", "两只黄鹂在翠绿柳树唱歌，一行白鹭飞上蓝蓝的天空"},
    {"梅花", "宋 · 王安石", "墙角数枝梅，|凌寒独自开。|遥知不是雪，|为有暗香来。", "寒冬里墙角梅花不怕冷，远远就能闻到甜甜的清香"}
};

#define POEM_BANK_COUNT ((int)(sizeof(g_poem_bank) / sizeof(g_poem_bank[0])))
static int g_poem_cursor = 0;

/* 去掉空格与书名号/引号等装饰，得到纯净诗名 */
static void poem_norm_title(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!in) return;
    size_t j = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && j + 1 < out_sz) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') { p++; continue; }
        if (p[0] == 0xE3 && (p[1] == 0x80) &&
            (p[2] == 0x8A || p[2] == 0x8B || p[2] == 0x88 || p[2] == 0x89 ||
             p[2] == 0x8C || p[2] == 0x8D || p[2] == 0x8E || p[2] == 0x8F)) {
            p += 3;
            continue;
        }
        if (p[0] == 0xE2 && p[1] == 0x80 &&
            (p[2] == 0x9C || p[2] == 0x9D || p[2] == 0x98 || p[2] == 0x99)) {
            p += 3;
            continue;
        }
        if ((p[0] == 0xC2 && p[1] == 0xB7) || *p == '"' || *p == '\'') { p += (p[0] == 0xC2) ? 2 : 1; continue; }
        out[j++] = (char)*p++;
    }
    out[j] = '\0';
}

/* 返回匹配分数：精确 > 输入包含的最长诗名 > 最短的包含输入的诗名；0 表示不匹配 */
static int poem_title_score(const char *target, const char *candidate)
{
    char nt[128], nc[128];
    poem_norm_title(target, nt, sizeof(nt));
    poem_norm_title(candidate, nc, sizeof(nc));
    if (!nt[0] || !nc[0]) return 0;
    if (strcmp(nt, nc) == 0) return 10000 + (int)strlen(nc);
    if (strstr(nt, nc)) return 5000 + (int)strlen(nc);
    if (strstr(nc, nt)) return 2000 + (int)strlen(nt) - (int)strlen(nc);
    return 0;
}

static const PoemItem *find_poem_in_bank(const char *title)
{
    if (!title || !title[0]) return NULL;
    const PoemItem *best = NULL;
    int best_score = 0;
    for (int i = 0; i < POEM_BANK_COUNT; i++) {
        int sc = poem_title_score(title, g_poem_bank[i].title);
        if (sc > best_score) {
            best_score = sc;
            best = &g_poem_bank[i];
        }
    }
    return best;
}

typedef struct {
    char title[64];
    char author[64];
    char lines[512];
    char meaning[256];
} CustomPoemBuf;

static void poem_cfg_load(char *grade, size_t grade_sz)
{
    snprintf(grade, grade_sz, "all");
    FILE *f = fopen("/var/upgrade/poem_cfg.conf", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "grade=", 6) == 0) {
            char *v = line + 6;
            size_t len = strlen(v);
            while (len > 0 && (v[len - 1] == '\n' || v[len - 1] == '\r' || v[len - 1] == ' ')) v[--len] = '\0';
            if (strcmp(v, "primary") == 0 || strcmp(v, "middle") == 0 || strcmp(v, "high") == 0 || strcmp(v, "all") == 0) {
                snprintf(grade, grade_sz, "%s", v);
            }
        }
    }
    fclose(f);
}

static bool parse_ext_bank_line(char *line, const char *grade_filter, CustomPoemBuf *out)
{
    char *parts[5] = {0};
    int np = 0;
    char *p = line;
    parts[np++] = p;
    while ((p = strchr(p, '\t')) != NULL && np < 5) {
        *p++ = '\0';
        parts[np++] = p;
    }
    if (np < 4 || !parts[1][0] || !parts[3][0]) return false;
    if (grade_filter && grade_filter[0] && strcmp(grade_filter, "all") != 0) {
        if (strcmp(parts[0], grade_filter) != 0) return false;
    }
    en_safe_copy(out->title, sizeof(out->title), parts[1]);
    en_safe_copy(out->author, sizeof(out->author), parts[2][0] ? parts[2] : "经典古诗文");
    en_safe_copy(out->lines, sizeof(out->lines), parts[3]);
    en_safe_copy(out->meaning, sizeof(out->meaning), (np >= 5 && parts[4][0]) ? parts[4] : "跟着小伙伴一句一句大声诵读吧！");
    return true;
}

static bool find_poem_in_ext_bank(const char *target_title, CustomPoemBuf *out)
{
    if (!target_title || !target_title[0]) return false;
    FILE *f = fopen("/mnt/udisk/poem_bank.txt", "r");
    if (!f) return false;
    char line[2048];
    bool found = false;
    int best_score = 0;
    CustomPoemBuf best;
    memset(&best, 0, sizeof(best));
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        CustomPoemBuf tmp;
        if (!parse_ext_bank_line(line, "all", &tmp)) continue;
        int sc = poem_title_score(target_title, tmp.title);
        if (sc > best_score) {
            best_score = sc;
            best = tmp;
            found = true;
            if (sc >= 10000) break;
        }
    }
    fclose(f);
    if (found) *out = best;
    return found;
}

static int count_ext_poems(const char *grade_filter)
{
    FILE *f = fopen("/mnt/udisk/poem_bank.txt", "r");
    if (!f) return 0;
    int cnt = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        CustomPoemBuf tmp;
        if (parse_ext_bank_line(line, grade_filter, &tmp)) cnt++;
    }
    fclose(f);
    return cnt;
}

static bool load_ext_poem_at(const char *grade_filter, int target_idx, CustomPoemBuf *out)
{
    if (target_idx < 0) return false;
    FILE *f = fopen("/mnt/udisk/poem_bank.txt", "r");
    if (!f) return false;
    int idx = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        CustomPoemBuf tmp;
        if (!parse_ext_bank_line(line, grade_filter, &tmp)) continue;
        if (idx == target_idx) {
            *out = tmp;
            fclose(f);
            return true;
        }
        idx++;
    }
    fclose(f);
    return false;
}

/* 解析单行自定义古诗：兼容新版 TAB 分列（诗名\t作者\t句1|句2|...\t意境，任意句数）与旧版 | 分列 */
static bool parse_custom_poem_line(char *line, CustomPoemBuf *out)
{
    if (strchr(line, '\t')) {
        char *parts[4] = {0};
        int np = 0;
        char *p = line;
        parts[np++] = p;
        while ((p = strchr(p, '\t')) != NULL && np < 4) {
            *p++ = '\0';
            parts[np++] = p;
        }
        if (np < 3 || !parts[0][0] || !parts[2][0]) return false;
        en_safe_copy(out->title, sizeof(out->title), parts[0]);
        en_safe_copy(out->author, sizeof(out->author), parts[1][0] ? parts[1] : "家长定制");
        en_safe_copy(out->lines, sizeof(out->lines), parts[2]);
        en_safe_copy(out->meaning, sizeof(out->meaning), (np >= 4 && parts[3][0]) ? parts[3] : "跟着小伙伴一句一句大声背诵吧！");
        return true;
    }
    char *parts[7] = {0};
    int np = 0;
    char *p = line;
    parts[np++] = p;
    while ((p = strchr(p, '|')) != NULL && np < 7) {
        *p++ = '\0';
        parts[np++] = p;
    }
    if (np < 6 || !parts[0][0]) return false;
    en_safe_copy(out->title, sizeof(out->title), parts[0]);
    en_safe_copy(out->author, sizeof(out->author), parts[1][0] ? parts[1] : "家长定制");
    {
        char lb[512];
        snprintf(lb, sizeof(lb), "%s|%s|%s|%s", parts[2], parts[3], parts[4], parts[5]);
        en_safe_copy(out->lines, sizeof(out->lines), lb);
    }
    en_safe_copy(out->meaning, sizeof(out->meaning), (np >= 7 && parts[6][0]) ? parts[6] : "跟着小伙伴一句一句大声背诵吧！");
    return true;
}

/* 从家长工作台自定义古诗库 (/mnt/udisk/custom_poems.txt) 查找 */
static bool load_custom_poem(const char *target_title, CustomPoemBuf *out)
{
    FILE *f = fopen("/mnt/udisk/custom_poems.txt", "r");
    if (!f) return false;
    char line[2048];
    bool want = (target_title && target_title[0]);
    bool found = false;
    int best_score = 0;
    CustomPoemBuf best;
    memset(&best, 0, sizeof(best));
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        CustomPoemBuf tmp;
        if (!parse_custom_poem_line(line, &tmp)) continue;
        if (!want) { best = tmp; found = true; break; }
        int sc = poem_title_score(target_title, tmp.title);
        if (sc > best_score) {
            best_score = sc;
            best = tmp;
            found = true;
            if (sc >= 10000) break;
        }
    }
    fclose(f);
    if (found) *out = best;
    return found;
}

/* 统计家长自定义古诗库条数，并支持按索引加载 */
static int count_custom_poems(void)
{
    FILE *f = fopen("/mnt/udisk/custom_poems.txt", "r");
    if (!f) return 0;
    int cnt = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        CustomPoemBuf tmp;
        if (parse_custom_poem_line(line, &tmp)) cnt++;
    }
    fclose(f);
    return cnt;
}

static bool load_custom_poem_at(int target_idx, CustomPoemBuf *out)
{
    if (target_idx < 0) return false;
    FILE *f = fopen("/mnt/udisk/custom_poems.txt", "r");
    if (!f) return false;
    int idx = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        CustomPoemBuf tmp;
        if (!parse_custom_poem_line(line, &tmp)) continue;
        if (idx == target_idx) {
            *out = tmp;
            fclose(f);
            return true;
        }
        idx++;
    }
    fclose(f);
    return false;
}

int study_poem_exec(const char *action, const char *title, const char *author,
                    const char *lines, const char *meaning, int highlight, int reveal,
                    char *out, size_t out_sz)
{
    StudyLedger l;
    StudyProfile prof;
    ledger_load(&l);
    profile_load(&prof);
    long ts = (long)time(NULL);

    char handoff[2560] = {0};
    bool has_ho = study_handoff_read("poem", handoff, sizeof(handoff));
    if (has_ho) study_from_hub_update(handoff);

    if (action && strcmp(action, "close") == 0) {
        write_card_json("{\"mode\":\"none\",\"ts\":0}\n");
        study_from_hub_clear();
        study_handoff_drop();
        snprintf(out, out_sz, "已关闭古诗卡片，回到待机时钟。");
        return 0;
    }
    if (!study_trial_allow(action, out, out_sz)) {
        return 0;
    }

    CustomPoemBuf cpbuf;
    PoemItem cpitem;
    const PoemItem *item = NULL;
    char grade_filter[16];
    poem_cfg_load(grade_filter, sizeof(grade_filter));

    /* 工作台/学习中心投屏交接：首次调用必须展示刚选中的那一首诗 */
    char ho_title[64] = {0}, ho_author[64] = {0}, ho_lines[704] = {0}, ho_meaning[256] = {0};
    int ho_reveal = -1, ho_hl = -1;
    bool used_ho = false;
    if (has_ho) {
        json_get_string(handoff, "title", ho_title, sizeof(ho_title));
        json_get_string(handoff, "author", ho_author, sizeof(ho_author));
        json_get_string(handoff, "lines", ho_lines, sizeof(ho_lines));
        json_get_string(handoff, "meaning", ho_meaning, sizeof(ho_meaning));
        json_get_int(handoff, "reveal", &ho_reveal);
        json_get_int(handoff, "hl", &ho_hl);
        study_handoff_drop();
        has_ho = false;
        if (ho_title[0]) {
            title = ho_title;
            if (ho_author[0]) author = ho_author;
            if (ho_lines[0]) lines = ho_lines;
            if (ho_meaning[0]) meaning = ho_meaning;
            used_ho = true;
        }
    }

    if (title && title[0]) {
        const PoemItem *builtin_pick = find_poem_in_bank(title);
        int best_sc = 0, best_kind = 0;
        CustomPoemBuf best_cp;
        memset(&best_cp, 0, sizeof(best_cp));
        if (load_custom_poem(title, &cpbuf)) {
            int sc = poem_title_score(title, cpbuf.title);
            if (sc > best_sc) { best_sc = sc; best_kind = 1; best_cp = cpbuf; }
        }
        if (find_poem_in_ext_bank(title, &cpbuf)) {
            int sc = poem_title_score(title, cpbuf.title);
            if (sc > best_sc) { best_sc = sc; best_kind = 2; best_cp = cpbuf; }
        }
        if (builtin_pick) {
            int sc = poem_title_score(title, builtin_pick->title);
            if (sc > best_sc) { best_sc = sc; best_kind = 3; }
        }
        if (best_kind == 1 || best_kind == 2) {
            cpbuf = best_cp;
            cpitem.title = cpbuf.title; cpitem.author = cpbuf.author;
            cpitem.lines = cpbuf.lines; cpitem.meaning = cpbuf.meaning;
            item = &cpitem;
        } else if (best_kind == 3) {
            item = builtin_pick;
        }
    }
    if (!item && (!action || strcmp(action, "next") == 0 || !title || !title[0])) {
        int custom_cnt = count_custom_poems();
        int ext_cnt = count_ext_poems(grade_filter);
        int bank_cnt = (ext_cnt > 0) ? ext_cnt : POEM_BANK_COUNT;
        int total_pool = custom_cnt + bank_cnt;
        for (int tries = 0; tries < total_pool; tries++) {
            int idx = g_poem_cursor % total_pool;
            g_poem_cursor++;
            const PoemItem *cand = NULL;
            if (idx < custom_cnt && load_custom_poem_at(idx, &cpbuf)) {
                cpitem.title = cpbuf.title; cpitem.author = cpbuf.author;
                cpitem.lines = cpbuf.lines; cpitem.meaning = cpbuf.meaning;
                cand = &cpitem;
            } else if (ext_cnt > 0 && load_ext_poem_at(grade_filter, idx >= custom_cnt ? idx - custom_cnt : idx, &cpbuf)) {
                cpitem.title = cpbuf.title; cpitem.author = cpbuf.author;
                cpitem.lines = cpbuf.lines; cpitem.meaning = cpbuf.meaning;
                cand = &cpitem;
            } else {
                cand = &g_poem_bank[(idx >= custom_cnt ? idx - custom_cnt : idx) % POEM_BANK_COUNT];
            }
            item = cand;
            if (!cand || !cand->title || !csv_contains(l.mastered_poem, cand->title)) break;
        }
    }

    char def_mean[96];
    snprintf(def_mean, sizeof(def_mean), "跟着%s一句一句大声背诵吧！", prof.bot_name);
    const char *use_title = (title && title[0]) ? title : (item ? item->title : "静夜思");
    const char *use_author = (author && author[0]) ? author : (item ? item->author : "古诗");
    const char *use_lines = (lines && lines[0]) ? lines : (item ? item->lines : "");
    const char *use_mean = (meaning && meaning[0]) ? meaning : (item ? item->meaning : def_mean);

    if (action && strcmp(action, "master") == 0) {
        if ((use_title[0] && strcmp(g_poem_reward_title, use_title) == 0) ||
            (use_title[0] && csv_contains(l.mastered_poem, use_title))) {
            snprintf(out, out_sz,
                     "《%s》已经掌握拿过金星啦，不重复加金星（现在累计%d颗金星）。"
                     "若%s说要/继续，立刻调用 self.study.poem(action=\"next\") 学下一首新诗，或 action=\"close\" 退出。",
                     use_title, l.stars, prof.child_name);
            return 0;
        }
        if (use_title[0]) csv_add(l.mastered_poem, sizeof(l.mastered_poem), use_title);
        l.stars++;
        ledger_touch_checkin(&l);
        ledger_save(&l);
        en_safe_copy(g_poem_reward_title, sizeof(g_poem_reward_title), use_title);

        char jbuf[512];
        char e_t[64];
        json_escape(use_title, e_t, sizeof(e_t));
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"reward\",\"from_hub\":%d,\"ts\":%ld,\"title\":\"背得真棒！\","
                 "\"sub\":\"会背《%s》  +1 颗金星\",\"stars\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, e_t, l.stars, l.streak);
        write_card_json(jbuf);

        snprintf(out, out_sz,
                 "【请立刻大声读出结果页】背得真棒！会背《%s》啦，奖励1颗金星，现在累计%d颗金星啦！"
                 "读完后必须热情问%s：“还要继续背下一首古诗吗？”"
                 "若%s说要/继续，立刻调用 self.study.poem(action=\"next\")；若说不要/不玩了，调用 self.study.poem(action=\"close\") 退出！",
                 use_title, l.stars, prof.child_name, prof.child_name);
        PLOG_I("STUDY", "poem master -> %s, stars=%d", use_title, l.stars);
        return 0;
    }

    int line_cnt = 1;
    for (const char *p = use_lines; *p; p++) {
        if (*p == '|') line_cnt++;
    }
    if (line_cnt > 8) line_cnt = 8;

    if (used_ho && (!action || strcmp(action, "master") != 0)) {
        if (ho_reveal >= 0) reveal = ho_reveal;
        if (ho_hl >= 1) highlight = ho_hl;
    }
    int is_quiz = (action && strcmp(action, "quiz") == 0) || (reveal >= 0 && reveal < line_cnt);
    int use_reveal = is_quiz ? (reveal >= 0 ? reveal : 1) : line_cnt;
    int use_hl = (highlight >= 1 && highlight <= line_cnt) ? highlight : (is_quiz ? (use_reveal < line_cnt ? use_reveal + 1 : line_cnt) : 1);

    char jbuf[2048];
    char e_t[64], e_a[64], e_l[704], e_m[256];
    json_escape(use_title, e_t, sizeof(e_t));
    json_escape(use_author, e_a, sizeof(e_a));
    json_escape(use_lines, e_l, sizeof(e_l));
    json_escape(use_mean, e_m, sizeof(e_m));
    snprintf(jbuf, sizeof(jbuf),
             "{\"mode\":\"poem\",\"from_hub\":%d,\"ts\":%ld,\"title\":\"%s\",\"author\":\"%s\","
             "\"lines\":\"%s\",\"meaning\":\"%s\",\"hl\":%d,\"reveal\":%d,\"stars\":%d,\"streak\":%d}\n",
             study_from_hub_flag(), ts, e_t, e_a, e_l, e_m, use_hl, use_reveal, l.stars, l.streak);
    write_card_json(jbuf);

    if (is_quiz) {
        snprintf(out, out_sz,
                 "已在屏幕开启《%s》接龙翻牌模式（已翻开前%d句，第%d句已遮挡）。全诗：%s。请念出前面已翻开的诗句，让%s接下一句！",
                 use_title, use_reveal, use_reveal < 4 ? use_reveal + 1 : 4, use_lines, prof.child_name);
    } else {
        snprintf(out, out_sz,
                 "已在屏幕展示古诗《%s》（%s）：%s。大意：%s。当前高亮第%d句，请温柔领读让%s跟着背！",
                 use_title, use_author, use_lines, use_mean, use_hl, prof.child_name);
    }
    PLOG_I("STUDY", "poem %s -> %s (hl=%d, reveal=%d)", action ? action : "show", use_title, use_hl, use_reveal);
    return 0;
}

/* ==================== 小学英语课标分级单词卡 (self.study.english) ==================== */
#define EN_CFG_PATH      "/var/upgrade/english_cfg.conf"
#define EN_CFG_TMP       "/var/upgrade/english_cfg.conf.tmp"
#define EN_BUILTIN_PATH  "/mnt/udisk/english_bank.txt"
#define EN_CUSTOM_PATH   "/mnt/udisk/custom_english.txt"
#define EN_BUILTIN_CAP   (96 * 1024)
#define EN_CUSTOM_CAP    (64 * 1024)

typedef struct {
    char word[32];
    char split[48];
    char ipa[40];
    char cn[32];
    char en_ex[96];
    char cn_ex[96];
    char level[12];
    char topic[24];
    int is_custom;
} EnWordBuf;

static void en_safe_copy(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0;
    while (src[i] && i + 1 < dst_sz) {
        unsigned char c = (unsigned char)src[i];
        size_t cl = 1;
        if ((c & 0xE0) == 0xC0) cl = 2;
        else if ((c & 0xF0) == 0xE0) cl = 3;
        else if ((c & 0xF8) == 0xF0) cl = 4;
        if (i + cl >= dst_sz) break;
        size_t k;
        bool ok = true;
        for (k = 1; k < cl; k++) {
            if (((unsigned char)src[i + k] & 0xC0) != 0x80) { ok = false; break; }
        }
        if (!ok) { i++; continue; }
        for (k = 0; k < cl; k++) dst[i + k] = src[i + k];
        i += cl;
    }
    dst[i] = '\0';
}

static void en_trim_str(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static bool en_valid_word_chars(const char *w)
{
    size_t n = strlen(w);
    if (n == 0 || n > 31) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)w[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '\'' || c == '.';
        if (!ok) return false;
    }
    return true;
}

static bool en_parse_line(const char *raw, int is_custom, EnWordBuf *out)
{
    char line[512];
    size_t i = 0, j = 0;
    if ((unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF) {
        i = 3;
    }
    while (raw[i] && j + 1 < sizeof(line)) {
        if ((unsigned char)raw[i] == 0xEF && (unsigned char)raw[i + 1] == 0xBD && (unsigned char)raw[i + 2] == 0x9C) {
            line[j++] = '|';
            i += 3;
        } else {
            line[j++] = raw[i++];
        }
    }
    line[j] = '\0';
    en_trim_str(line);
    if (!line[0] || line[0] == '#') return false;
    for (const unsigned char *p = (const unsigned char *)line; *p; p++) {
        if ((*p < 0x20 && *p != '\t') || *p == 0x7F) return false;
    }
    char *cols[8] = {0};
    int nc = 0;
    char *p = line;
    cols[nc++] = p;
    while (*p && nc < 8) {
        if (*p == '|') { *p = '\0'; cols[nc++] = p + 1; }
        p++;
    }
    for (int k = 0; k < nc; k++) en_trim_str(cols[k]);

    const char *w = cols[0];
    const char *sp = "", *ipa = "", *cn = "", *ex = "", *cex = "", *lv = "", *topic = "";
    if (nc == 2) {
        cn = cols[1];
    } else if (nc >= 4) {
        sp = cols[1];
        ipa = cols[2];
        cn = cols[3];
        if (nc >= 5) ex = cols[4];
        if (nc >= 6) cex = cols[5];
        if (nc >= 7) lv = cols[6];
        if (nc >= 8) topic = cols[7];
    } else {
        return false;
    }
    if (!en_valid_word_chars(w) || !cn[0]) return false;

    memset(out, 0, sizeof(*out));
    en_safe_copy(out->word, sizeof(out->word), w);
    en_safe_copy(out->split, sizeof(out->split), sp[0] ? sp : w);
    en_safe_copy(out->ipa, sizeof(out->ipa), ipa);
    en_safe_copy(out->cn, sizeof(out->cn), cn);
    en_safe_copy(out->en_ex, sizeof(out->en_ex), ex);
    en_safe_copy(out->cn_ex, sizeof(out->cn_ex), cex);
    out->is_custom = is_custom;
    if (strcmp(lv, "L1") == 0 || strcmp(lv, "L2") == 0 || strcmp(lv, "L3") == 0) {
        en_safe_copy(out->level, sizeof(out->level), lv);
    } else {
        en_safe_copy(out->level, sizeof(out->level), is_custom ? "自定" : "L2");
    }
    en_safe_copy(out->topic, sizeof(out->topic), topic[0] ? topic : (is_custom ? "自定义" : "核心词"));
    return true;
}

static void en_load_cfg(char *lv_out, size_t lv_sz)
{
    snprintf(lv_out, lv_sz, "all");
    FILE *f = fopen(EN_CFG_PATH, "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        en_trim_str(line);
        if (strncmp(line, "level=", 6) == 0) {
            const char *v = line + 6;
            if (strcmp(v, "L1") == 0 || strcmp(v, "L2") == 0 || strcmp(v, "L3") == 0 ||
                strcmp(v, "custom") == 0 || strcmp(v, "all") == 0) {
                snprintf(lv_out, lv_sz, "%s", v);
            }
        }
    }
    fclose(f);
}

static void en_save_cfg(const char *lv)
{
    const char *use = "all";
    if (lv && (strcasecmp(lv, "L1") == 0 || strcmp(lv, "1") == 0)) use = "L1";
    else if (lv && (strcasecmp(lv, "L2") == 0 || strcmp(lv, "2") == 0)) use = "L2";
    else if (lv && (strcasecmp(lv, "L3") == 0 || strcmp(lv, "3") == 0)) use = "L3";
    else if (lv && (strcasecmp(lv, "custom") == 0 || strcmp(lv, "4") == 0)) use = "custom";
    FILE *f = fopen(EN_CFG_TMP, "w");
    if (!f) return;
    fprintf(f, "level=%s\n", use);
    fclose(f);
    rename(EN_CFG_TMP, EN_CFG_PATH);
}

static bool en_match_lv(const EnWordBuf *it, const char *lv)
{
    if (!lv || !lv[0] || strcasecmp(lv, "all") == 0) return true;
    if (strcasecmp(lv, "custom") == 0) return it->is_custom != 0;
    return strcasecmp(it->level, lv) == 0;
}

#define EN_CUSTOM_CACHE_MAX 500
static EnWordBuf g_en_custom_cache[EN_CUSTOM_CACHE_MAX];
static int g_en_custom_cache_cnt = 0;
static time_t g_en_custom_cache_mtime = -1;
static bool g_en_custom_cache_init = false;

/* 自定义词库去重缓存（按单词忽略大小写保留首次出现），内置库中与自定义重名的词直接跳过 */
static void en_refresh_custom_cache(void)
{
    struct stat st;
    time_t mt = 0;
    size_t fsz = 0;
    if (stat(EN_CUSTOM_PATH, &st) == 0) {
        mt = st.st_mtime;
        fsz = (size_t)(st.st_size > 0 ? st.st_size : 0);
    }
    if (g_en_custom_cache_init && mt == g_en_custom_cache_mtime) return;
    g_en_custom_cache_init = true;
    g_en_custom_cache_mtime = mt;
    g_en_custom_cache_cnt = 0;
    if (mt == 0 || fsz == 0 || fsz > EN_CUSTOM_CAP) return;
    FILE *f = fopen(EN_CUSTOM_PATH, "r");
    if (!f) return;
    char raw[512];
    EnWordBuf tmp;
    while (fgets(raw, sizeof(raw), f) && g_en_custom_cache_cnt < EN_CUSTOM_CACHE_MAX) {
        if (!en_parse_line(raw, 1, &tmp)) continue;
        bool dup = false;
        for (int i = 0; i < g_en_custom_cache_cnt; i++) {
            if (strcasecmp(g_en_custom_cache[i].word, tmp.word) == 0) { dup = true; break; }
        }
        if (dup) continue;
        g_en_custom_cache[g_en_custom_cache_cnt++] = tmp;
    }
    fclose(f);
}

static bool en_word_in_custom_cache(const char *word)
{
    for (int i = 0; i < g_en_custom_cache_cnt; i++) {
        if (strcasecmp(g_en_custom_cache[i].word, word) == 0) return true;
    }
    return false;
}

static int en_scan_file(const char *path, size_t max_bytes, int is_custom,
                        const char *lv, const char *target_word,
                        int pick_idx, EnWordBuf *picked, int *total_io)
{
    en_refresh_custom_cache();
    if (is_custom) {
        for (int i = 0; i < g_en_custom_cache_cnt; i++) {
            EnWordBuf *tmp = &g_en_custom_cache[i];
            if (target_word && target_word[0]) {
                if (strcasecmp(tmp->word, target_word) == 0) {
                    *picked = *tmp;
                    return 1;
                }
                continue;
            }
            if (!en_match_lv(tmp, lv)) continue;
            if (*total_io == pick_idx) *picked = *tmp;
            (*total_io)++;
        }
        return 0;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || (size_t)st.st_size > max_bytes) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char raw[512];
    int found_exact = 0;
    EnWordBuf tmp;
    while (fgets(raw, sizeof(raw), f)) {
        if (!en_parse_line(raw, is_custom, &tmp)) continue;
        if (en_word_in_custom_cache(tmp.word)) continue;
        if (target_word && target_word[0]) {
            if (strcasecmp(tmp.word, target_word) == 0) {
                *picked = tmp;
                found_exact = 1;
                break;
            }
            continue;
        }
        if (!en_match_lv(&tmp, lv)) continue;
        if (*total_io == pick_idx) *picked = tmp;
        (*total_io)++;
    }
    fclose(f);
    return found_exact;
}

static int g_en_voice_idx = 0;

static void en_count_filtered(const char *lv, int *out_total)
{
    int total = 0;
    EnWordBuf tmp;
    memset(&tmp, 0, sizeof(tmp));
    en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, lv, NULL, -1, &tmp, &total);
    en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, lv, NULL, -1, &tmp, &total);
    if (out_total) *out_total = total;
}

static int en_find_word_pos(const char *word, const char *lv)
{
    if (!word || !word[0]) return -1;
    int custom_total = 0, builtin_total = 0;
    EnWordBuf d;
    memset(&d, 0, sizeof(d));
    en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, lv, NULL, -1, &d, &custom_total);
    en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, lv, NULL, -1, &d, &builtin_total);
    for (int i = 0; i < custom_total + builtin_total; i++) {
        EnWordBuf cur;
        memset(&cur, 0, sizeof(cur));
        int io = 0;
        if (i < custom_total) {
            en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, lv, NULL, i, &cur, &io);
        } else {
            en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, lv, NULL, i - custom_total, &cur, &io);
        }
        if (strcasecmp(cur.word, word) == 0) return i;
    }
    return -1;
}

int study_english_exec(const char *action, const char *word, const char *level,
                       int quiz, char *out, size_t out_sz)
{
    if (!study_trial_allow(action, out, out_sz)) {
        return 0;
    }

    StudyProfile prof;
    profile_load(&prof);
    StudyLedger l;
    ledger_load(&l);
    long ts = (long)time(NULL);

    char handoff[2560] = {0};
    bool has_ho = study_handoff_read("english", handoff, sizeof(handoff));
    if (has_ho) study_from_hub_update(handoff);

    if (action && strcmp(action, "close") == 0) {
        char jbuf[128];
        snprintf(jbuf, sizeof(jbuf), "{\"mode\":\"none\",\"ts\":%ld}\n", ts);
        write_card_json(jbuf);
        study_from_hub_clear();
        study_handoff_drop();
        snprintf(out, out_sz, "已关闭英语单词卡，回到桌面时钟。");
        return 0;
    }

    if (action && strcmp(action, "level") == 0) {
        en_save_cfg(level);
        g_en_voice_idx = 0;
        study_handoff_drop();
        char cur_lv[16];
        en_load_cfg(cur_lv, sizeof(cur_lv));
        snprintf(out, out_sz, "已将英语单词分级切换为 %s，接下来喊“下一个单词”就会从这一级出题。", cur_lv);
        PLOG_I("STUDY", "english level -> %s", cur_lv);
        return 0;
    }

    char active_lv[16];
    if (level && level[0]) {
        en_safe_copy(active_lv, sizeof(active_lv), level);
        if (strcasecmp(active_lv, "1") == 0) snprintf(active_lv, sizeof(active_lv), "L1");
        else if (strcasecmp(active_lv, "2") == 0) snprintf(active_lv, sizeof(active_lv), "L2");
        else if (strcasecmp(active_lv, "3") == 0) snprintf(active_lv, sizeof(active_lv), "L3");
    } else {
        en_load_cfg(active_lv, sizeof(active_lv));
    }

    EnWordBuf picked;
    memset(&picked, 0, sizeof(picked));
    int total = 0;
    int got = 0;

    /* 解析投屏交接单里的目标单词 */
    char ho_word[48] = {0}, ho_split[72] = {0}, ho_ipa[64] = {0}, ho_cn[48] = {0};
    char ho_en_ex[128] = {0}, ho_cn_ex[128] = {0}, ho_level[24] = {0}, ho_topic[48] = {0};
    int ho_quiz = 0, ho_idx = 0, ho_total = 0;
    if (has_ho) {
        json_get_string(handoff, "word", ho_word, sizeof(ho_word));
        json_get_string(handoff, "split", ho_split, sizeof(ho_split));
        json_get_string(handoff, "ipa", ho_ipa, sizeof(ho_ipa));
        json_get_string(handoff, "cn", ho_cn, sizeof(ho_cn));
        json_get_string(handoff, "en_ex", ho_en_ex, sizeof(ho_en_ex));
        json_get_string(handoff, "cn_ex", ho_cn_ex, sizeof(ho_cn_ex));
        json_get_string(handoff, "level", ho_level, sizeof(ho_level));
        json_get_string(handoff, "topic", ho_topic, sizeof(ho_topic));
        json_get_int(handoff, "quiz", &ho_quiz);
        json_get_int(handoff, "idx", &ho_idx);
        json_get_int(handoff, "total", &ho_total);
    }

    if (action && strcmp(action, "status") == 0) {
        en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, active_lv, NULL, -1, &picked, &total);
        en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, active_lv, NULL, -1, &picked, &total);
        snprintf(out, out_sz, "当前英语分级为 %s，共 %d 个单词。累计已获得 %d 颗金星。",
                 active_lv, total, l.stars);
        return 0;
    }

    if (action && strcmp(action, "master") == 0) {
        if (has_ho) {
            if ((!word || !word[0]) && ho_word[0]) word = ho_word;
            study_handoff_drop();
            has_ho = false;
        }
        const char *mw = (word && word[0]) ? word : "这个单词";
        if ((mw[0] && strcasecmp(g_en_reward_word, mw) == 0) ||
            (word && word[0] && csv_contains(l.mastered_en, mw))) {
            snprintf(out, out_sz,
                     "单词 %s 已经掌握拿过金星啦，不重复加金星（现在累计%d颗金星）。"
                     "若%s说要/继续，立刻调用 self.study.english(action=\"next\") 学下一个新单词，或 action=\"close\" 退出。",
                     mw, l.stars, prof.child_name);
            return 0;
        }
        if (word && word[0]) csv_add(l.mastered_en, sizeof(l.mastered_en), mw);
        l.stars++;
        ledger_touch_checkin(&l);
        ledger_save(&l);
        en_safe_copy(g_en_reward_word, sizeof(g_en_reward_word), mw);
        char ew[48];
        json_escape(mw, ew, sizeof(ew));
        char jbuf[512];
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"reward\",\"from_hub\":%d,\"ts\":%ld,\"title\":\"读得真棒！\","
                 "\"sub\":\"掌握单词 %s  +1 颗金星\",\"stars\":%d,\"streak\":%d}\n",
                 study_from_hub_flag(), ts, ew, l.stars, l.streak);
        write_card_json(jbuf);
        snprintf(out, out_sz,
                 "【请立刻大声读出结果页】太棒啦！学会单词 %s，奖励1颗金星，现在累计%d颗金星啦！"
                 "读完后热情问%s：“还要继续学下一个英语单词吗？”"
                 "若说要/继续，立刻调用 self.study.english(action=\"next\")；若说不学了，调用 self.study.english(action=\"close\")。",
                 mw, l.stars, prof.child_name);
        return 0;
    }

    /* 先消费投屏交接单：工作台/学习中心选中的单词必须原样展示 */
    int idx_show = 0;
    if (has_ho) {
        if (ho_word[0]) {
            int pos = en_find_word_pos(ho_word, active_lv);
            if (pos < 0) pos = en_find_word_pos(ho_word, "all");
            if (pos >= 0) g_en_voice_idx = (pos + 1);
            en_safe_copy(picked.word, sizeof(picked.word), ho_word);
            en_safe_copy(picked.split, sizeof(picked.split), ho_split[0] ? ho_split : ho_word);
            en_safe_copy(picked.ipa, sizeof(picked.ipa), ho_ipa);
            en_safe_copy(picked.cn, sizeof(picked.cn), ho_cn);
            en_safe_copy(picked.en_ex, sizeof(picked.en_ex), ho_en_ex);
            en_safe_copy(picked.cn_ex, sizeof(picked.cn_ex), ho_cn_ex);
            en_safe_copy(picked.level, sizeof(picked.level), ho_level[0] ? ho_level : "L2");
            en_safe_copy(picked.topic, sizeof(picked.topic), ho_topic[0] ? ho_topic : "核心词");
            if (ho_quiz) quiz = 1;
            if (ho_idx > 0) idx_show = ho_idx;
            else if (pos >= 0) idx_show = pos + 1;
            total = ho_total;
            if (total <= 0) en_count_filtered(active_lv, &total);
            got = 1;
        }
        study_handoff_drop();
        has_ho = false;
    }

    /* 再尝试按用户指定的单词精确查找 */
    int word_not_found = 0;
    if (!got && word && word[0]) {
        got = en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, "all", word, -1, &picked, &total);
        if (!got) got = en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, "all", word, -1, &picked, &total);
        if (!got) word_not_found = 1;
    }

    if (got && idx_show == 0 && picked.word[0]) {
        /* 指定单词命中时同样回填它在所属分级中的序号，避免卡片没有 x/N 进度 */
        const char *lv_show = picked.level;
        if (picked.is_custom && strcmp(picked.level, "自定") == 0) lv_show = "custom";
        int pos = en_find_word_pos(picked.word, lv_show);
        if (pos < 0 && strcmp(lv_show, "custom") != 0) pos = en_find_word_pos(picked.word, "all");
        int cnt = 0;
        en_count_filtered(lv_show, &cnt);
        if (cnt <= 0) {
            cnt = 0;
            EnWordBuf tmp_cnt;
            memset(&tmp_cnt, 0, sizeof(tmp_cnt));
            en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, lv_show, NULL, -1, &tmp_cnt, &cnt);
            en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, lv_show, NULL, -1, &tmp_cnt, &cnt);
        }
        if (total <= 0) total = cnt;
        if (pos >= 0) idx_show = pos + 1;
    }
    if (!got) {
        en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, active_lv, NULL, -1, &picked, &total);
        en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, active_lv, NULL, -1, &picked, &total);
        if (total <= 0) {
            snprintf(active_lv, sizeof(active_lv), "all");
            en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, "all", NULL, -1, &picked, &total);
            en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, "all", NULL, -1, &picked, &total);
        }
        if (total > 0) {
            int pick = 0;
            for (int tries = 0; tries < total; tries++) {
                int cand_idx = (g_en_voice_idx + tries) % total;
                int cur = 0;
                memset(&picked, 0, sizeof(picked));
                en_scan_file(EN_CUSTOM_PATH, EN_CUSTOM_CAP, 1, active_lv, NULL, cand_idx, &picked, &cur);
                en_scan_file(EN_BUILTIN_PATH, EN_BUILTIN_CAP, 0, active_lv, NULL, cand_idx, &picked, &cur);
                pick = cand_idx;
                if (!picked.word[0] || !csv_contains(l.mastered_en, picked.word)) break;
            }
            if (action && strcmp(action, "next") == 0) g_en_voice_idx = (pick + 1) % total;
            idx_show = pick + 1;
            got = picked.word[0] ? 1 : 0;
        }
    }

    if (!got) {
        snprintf(picked.word, sizeof(picked.word), "apple");
        snprintf(picked.split, sizeof(picked.split), "ap·ple");
        snprintf(picked.ipa, sizeof(picked.ipa), "/ˈæp.əl/");
        snprintf(picked.cn, sizeof(picked.cn), "苹果");
        snprintf(picked.en_ex, sizeof(picked.en_ex), "I like red apples.");
        snprintf(picked.cn_ex, sizeof(picked.cn_ex), "我喜欢红苹果。");
        snprintf(picked.level, sizeof(picked.level), "L1");
        snprintf(picked.topic, sizeof(picked.topic), "水果食物");
    }

    int is_quiz = (quiz != 0) || (action && strcmp(action, "quiz") == 0);
    char ew[48], esp[72], eipa[64], ecn[48], eex[128], ecex[128], elv[24], etp[48];
    json_escape(picked.word, ew, sizeof(ew));
    json_escape(picked.split, esp, sizeof(esp));
    json_escape(picked.ipa, eipa, sizeof(eipa));
    json_escape(picked.cn, ecn, sizeof(ecn));
    json_escape(picked.en_ex, eex, sizeof(eex));
    json_escape(picked.cn_ex, ecex, sizeof(ecex));
    json_escape(picked.level, elv, sizeof(elv));
    json_escape(picked.topic, etp, sizeof(etp));

    char jbuf[1280];
    snprintf(jbuf, sizeof(jbuf),
             "{\"mode\":\"english\",\"from_hub\":%d,\"ts\":%ld,\"word\":\"%s\",\"split\":\"%s\","
             "\"ipa\":\"%s\",\"cn\":\"%s\",\"en_ex\":\"%s\",\"cn_ex\":\"%s\","
             "\"level\":\"%s\",\"topic\":\"%s\",\"quiz\":%d,\"idx\":%d,\"total\":%d,"
             "\"stars\":%d,\"streak\":%d}\n",
             study_from_hub_flag(), ts, ew, esp, eipa, ecn, eex, ecex, elv, etp, is_quiz ? 1 : 0,
             idx_show, total, l.stars, l.streak);
    write_card_json(jbuf);

    char nf_prefix[80] = "";
    if (word_not_found) {
        char enw[48];
        json_escape(word, enw, sizeof(enw));
        snprintf(nf_prefix, sizeof(nf_prefix), "单词库里暂时没有「%s」，", enw);
    }

    if (is_quiz) {
        snprintf(out, out_sz,
                 "%s已在屏幕开启英语考一考：%s（%s，%s）。中文和例句关键词已隐藏，请读出单词并问%s这是什么意思！",
                 nf_prefix, picked.word, picked.ipa, picked.level, prof.child_name);
    } else {
        snprintf(out, out_sz,
                 "%s已在屏幕展示英语单词：%s（拼读 %s，音标 %s，中文：%s，例句：%s %s，分级 %s）。请用自然拼读慢速领读一遍，再请%s跟读！",
                 nf_prefix, picked.word, picked.split, picked.ipa, picked.cn, picked.en_ex, picked.cn_ex,
                 picked.level, prof.child_name);
    }
    PLOG_I("STUDY", "english %s -> %s (%s, quiz=%d)", action ? action : "show", picked.word, picked.level, is_quiz);
    return 0;
}

#define PINYIN_MASTER_COOLDOWN_SEC 8
static long g_pinyin_last_master_ts = 0;

int study_pinyin_exec(const char *action, const char *letter,
                      char *out, size_t out_sz)
{
    (void)letter;
    if (!study_trial_allow(action, out, out_sz)) {
        return 0;
    }

    StudyProfile prof;
    profile_load(&prof);
    StudyLedger l;
    ledger_load(&l);
    long ts = (long)time(NULL);

    char handoff[2560] = {0};
    bool has_ho = study_handoff_read("pinyin", handoff, sizeof(handoff));
    if (has_ho) study_from_hub_update(handoff);

    if (action && strcmp(action, "close") == 0) {
        char jbuf[128];
        snprintf(jbuf, sizeof(jbuf), "{\"mode\":\"none\",\"ts\":%ld}\n", ts);
        write_card_json(jbuf);
        study_from_hub_clear();
        study_handoff_drop();
        snprintf(out, out_sz, "已关闭拼音乐园，回到桌面时钟。");
        return 0;
    }

    if (action && strcmp(action, "master") == 0) {
        if (g_pinyin_last_master_ts > 0 && ts - g_pinyin_last_master_ts < PINYIN_MASTER_COOLDOWN_SEC) {
            snprintf(out, out_sz, "这个刚刚奖励过金星啦，先带%s学下一个拼音内容，读完新的再奖励哦（现在累计%d颗）。",
                     prof.child_name, l.stars);
            return 0;
        }
        g_pinyin_last_master_ts = ts;
        l.stars += 1;
        ledger_touch_checkin(&l);
        ledger_save(&l);
        char jbuf[256];
        snprintf(jbuf, sizeof(jbuf),
                 "{\"mode\":\"reward\",\"ts\":%ld,\"title\":\"拼音小达人！\",\"sub\":\"+1 颗小金星\",\"stars\":%d}\n",
                 ts, l.stars);
        write_card_json(jbuf);
        snprintf(out, out_sz, "太棒了！%s读得非常标准，奖励1颗小金星（累计%d颗）！请热情夸奖鼓励一下。",
                 prof.child_name, l.stars);
        return 0;
    }

    if (has_ho) {
        char cat[32] = {0}, lstr[48] = {0}, rhyme[128] = {0}, sample[128] = {0}, blend[32] = {0};
        int tab = 0, tone = 1, valid = 1;
        json_get_string(handoff, "cat", cat, sizeof(cat));
        json_get_string(handoff, "letter", lstr, sizeof(lstr));
        json_get_string(handoff, "rhyme", rhyme, sizeof(rhyme));
        json_get_string(handoff, "sample", sample, sizeof(sample));
        json_get_string(handoff, "blend", blend, sizeof(blend));
        json_get_int(handoff, "tab", &tab);
        json_get_int(handoff, "tone", &tone);
        json_get_int(handoff, "valid", &valid);

        if (tab == 1) {
            if (valid && blend[0]) {
                snprintf(out, out_sz,
                         "当前屏幕正在玩拼音拼读积木：%s 拼成第%d声「%s」。请先用普通话慢速带读声母和韵母，再拼出「%s」并组一个常用词，最后邀请%s大声跟读！",
                         lstr[0] ? lstr : "声母和韵母", tone, blend, blend, prof.child_name);
            } else {
                snprintf(out, out_sz,
                         "当前屏幕选中的 %s 不能拼成合法普通话音节，请温柔提醒%s换一个韵母积木试试看！",
                         lstr[0] ? lstr : "声母和韵母", prof.child_name);
            }
        } else {
            snprintf(out, out_sz,
                     "当前屏幕正在学习小学拼音（%s）：「%s」（第%d声，顺口溜：%s，例词：%s）。请用亲切生动的语气带%s读一遍，念一遍顺口溜和例词，再请%s跟读！",
                     cat[0] ? cat : "拼音", lstr[0] ? lstr : "b", tone,
                     rhyme[0] ? rhyme : "大声拼读", sample[0] ? sample : "练习拼读",
                     prof.child_name, prof.child_name);
        }
        PLOG_I("STUDY", "pinyin handoff tab=%d letter=%s blend=%s", tab, lstr, blend);
        return 0;
    }

    snprintf(out, out_sz,
             "请用生动可爱的语气陪%s一起学汉语拼音！可以从声母 b p m f 开始，教顺口溜并请%s跟读。",
             prof.child_name, prof.child_name);
    return 0;
}

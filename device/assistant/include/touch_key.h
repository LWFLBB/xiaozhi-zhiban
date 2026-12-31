#ifndef TOUCH_KEY_H
#define TOUCH_KEY_H

#include <stdint.h>
#include <pthread.h>

typedef struct {
    int fd;
    pthread_t thread;
    int thread_created;
    int wake_pipe[2];   /* destroy 自唤醒管道: 线程 poll 同时等待事件 fd 与管道, 关闭时零延迟退出 */
    volatile int running;
    volatile int pending_key;
    void (*on_key)(int key_code, void* user_data);
    void* user_data;
} touch_key_t;

int touch_key_init(touch_key_t* tk,
                   void (*on_key)(int key_code, void* user_data),
                   void* user_data);
void touch_key_destroy(touch_key_t* tk);

#endif

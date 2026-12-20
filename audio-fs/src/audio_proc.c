#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>

#include "audio.h"

struct audio_proc {
    audio_proc_process_t process;
    audio_proc_destroy_t destroy;
    void *data;
};

audio_proc_t *audio_proc_create(const audio_proc_process_t process,
                                const audio_proc_destroy_t destroy,
                                void *data) {
    audio_proc_t *proc = malloc(sizeof(audio_proc_t));
    if(proc == NULL) {
        return NULL;
    }

    proc->process = process;
    proc->destroy = destroy;
    proc->data = data;

    return proc;
}

void audio_proc_destroy(audio_proc_t *proc) {
    if(proc->destroy != NULL) {
        proc->destroy(proc->data);
    }

    free(proc);
}

bool audio_proc_process(audio_proc_t *proc) {
    bool ended = true;
    if(proc->process != NULL) {
        ended = proc->process(proc->data);
    }
    return ended;
}

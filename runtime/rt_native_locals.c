/* Per-task instances of initializer images from linked native objects. */
struct native_task_locals {
    const void *image;
    void *block;
    struct native_task_locals *next;
};

static void *native_locals_get(struct native_task_locals **head, const void *image,
                               size_t size, size_t align)
{
    for (struct native_task_locals *e = *head; e; e = e->next)
        if (e->image == image)
            return e->block;
    struct native_task_locals *e = malloc(sizeof *e);
    if (!e)
        out_of_memory("a task's native local variables");
    e->image = image;
    e->block = rt_object_alloc(size ? size : 1, align);
    if (!e->block)
        out_of_memory("a task's native local variables");
    if (size)
        memcpy(e->block, image, size);
    e->next = *head;
    *head = e;
    return e->block;
}

static void native_locals_free(struct native_task_locals **head)
{
    while (*head) {
        struct native_task_locals *entry = *head;
        *head = entry->next;
        rt_object_free(entry->block);
        free(entry);
    }
}

#ifndef FBUF_H
#define FBUF_H

#define TD_FBUF_IN_WASM 1

/* tinydock: file data stays in wasm memory (C buffers), so a snapshot of
   the memory holds the whole filesystem state. */
typedef struct {
#if defined(EMSCRIPTEN) && !defined(TD_FBUF_IN_WASM)
    int handle;
#else
    uint8_t *data;
#endif
    size_t allocated_size;
} FileBuffer;

void file_buffer_init(FileBuffer *bs);
void file_buffer_reset(FileBuffer *bs);
int file_buffer_resize(FileBuffer *bs, size_t new_size);
void file_buffer_write(FileBuffer *bs, size_t offset, const uint8_t *buf,
                       size_t size);
void file_buffer_set(FileBuffer *bs, size_t offset, int val, size_t size);
void file_buffer_read(FileBuffer *bs, size_t offset, uint8_t *buf,
                      size_t size);

#endif /* FBUF_H */

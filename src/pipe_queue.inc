#define PIPE_Q_CAP (128u * 1024u * 1024u)

typedef struct {
    HANDLE hFile;
    HANDLE hThread;
    CRITICAL_SECTION cs;
    HANDLE evNotEmpty;
    HANDLE evNotFull;
    uint8_t* buf;
    size_t head;
    size_t tail;
    size_t used;
    volatile int eof;
    volatile int err;
    int is_writer;
} PipeQueue;

static PipeQueue* g_pq_in = NULL;
static PipeQueue* g_pq_out = NULL;

static DWORD WINAPI pipe_reader_thread(LPVOID param) {
    PipeQueue* q = (PipeQueue*)param;
    uint8_t* tmp = (uint8_t*)malloc(RING_BATCH);
    if (!tmp) { EnterCriticalSection(&q->cs); q->err = 1; q->eof = 1; SetEvent(q->evNotEmpty); LeaveCriticalSection(&q->cs); return 1; }
    while (1) {
        DWORD got = 0;
        if (!ReadFile(q->hFile, tmp, RING_BATCH, &got, NULL) || got == 0) {
            EnterCriticalSection(&q->cs); q->eof = 1; SetEvent(q->evNotEmpty); LeaveCriticalSection(&q->cs);
            break;
        }
        size_t off = 0;
        while (off < (size_t)got) {
            EnterCriticalSection(&q->cs);
            while (q->used == PIPE_Q_CAP && !q->err) {
                LeaveCriticalSection(&q->cs); WaitForSingleObject(q->evNotFull, 20); EnterCriticalSection(&q->cs);
            }
            if (q->err) { LeaveCriticalSection(&q->cs); free(tmp); return 1; }
            size_t space = PIPE_Q_CAP - q->used;
            size_t n = ((size_t)got - off < space) ? ((size_t)got - off) : space;
            size_t p1 = PIPE_Q_CAP - q->tail;
            if (p1 >= n) { memcpy(q->buf + q->tail, tmp + off, n); q->tail = (q->tail + n) % PIPE_Q_CAP; }
            else { memcpy(q->buf + q->tail, tmp + off, p1); memcpy(q->buf, tmp + off + p1, n - p1); q->tail = n - p1; }
            q->used += n; SetEvent(q->evNotEmpty); LeaveCriticalSection(&q->cs);
            off += n;
        }
    }
    free(tmp); return 0;
}

static DWORD WINAPI pipe_writer_thread(LPVOID param) {
    PipeQueue* q = (PipeQueue*)param;
    uint8_t* tmp = (uint8_t*)malloc(RING_BATCH);
    if (!tmp) { EnterCriticalSection(&q->cs); q->err = 1; SetEvent(q->evNotFull); LeaveCriticalSection(&q->cs); return 1; }
    while (1) {
        EnterCriticalSection(&q->cs);
        while (q->used == 0 && !q->eof && !q->err) {
            LeaveCriticalSection(&q->cs); WaitForSingleObject(q->evNotEmpty, 20); EnterCriticalSection(&q->cs);
        }
        if (q->err || (q->used == 0 && q->eof)) { LeaveCriticalSection(&q->cs); break; }
        size_t n = (q->used > RING_BATCH) ? RING_BATCH : q->used;
        size_t p1 = PIPE_Q_CAP - q->head;
        if (p1 >= n) { memcpy(tmp, q->buf + q->head, n); q->head = (q->head + n) % PIPE_Q_CAP; }
        else { memcpy(tmp, q->buf + q->head, p1); memcpy(tmp + p1, q->buf, n - p1); q->head = n - p1; }
        q->used -= n; SetEvent(q->evNotFull); LeaveCriticalSection(&q->cs);

        size_t off = 0;
        while (off < n) {
            DWORD written = 0;
            if (!WriteFile(q->hFile, tmp + off, (DWORD)(n - off), &written, NULL) || written == 0) {
                EnterCriticalSection(&q->cs); q->err = 1; SetEvent(q->evNotFull); LeaveCriticalSection(&q->cs);
                free(tmp); return 1;
            }
            off += (size_t)written;
        }
    }
    free(tmp); return 0;
}

static PipeQueue* pipe_queue_start(HANDLE hFile, int is_writer) {
    PipeQueue* q = (PipeQueue*)calloc(1, sizeof(PipeQueue));
    if (!q) return NULL;
    q->buf = (uint8_t*)malloc(PIPE_Q_CAP);
    if (!q->buf) { free(q); return NULL; }
    q->hFile = hFile; q->is_writer = is_writer;
    InitializeCriticalSection(&q->cs);
    q->evNotEmpty = CreateEventA(NULL, FALSE, FALSE, NULL);
    q->evNotFull = CreateEventA(NULL, FALSE, TRUE, NULL);
    if (!q->evNotEmpty || !q->evNotFull) {
        if (q->evNotEmpty) CloseHandle(q->evNotEmpty);
        if (q->evNotFull) CloseHandle(q->evNotFull);
        DeleteCriticalSection(&q->cs); free(q->buf); free(q); return NULL;
    }
    q->hThread = CreateThread(NULL, 0, is_writer ? pipe_writer_thread : pipe_reader_thread, q, 0, NULL);
    if (!q->hThread) {
        CloseHandle(q->evNotEmpty); CloseHandle(q->evNotFull); DeleteCriticalSection(&q->cs);
        free(q->buf); free(q); return NULL;
    }
    return q;
}

static BOOL pipe_queue_finish(PipeQueue* q) {
    if (!q) return TRUE;
    EnterCriticalSection(&q->cs);
    if (!q->is_writer && !q->eof) q->err = 1;
    q->eof = 1;
    SetEvent(q->evNotEmpty); SetEvent(q->evNotFull);
    LeaveCriticalSection(&q->cs);
    WaitForSingleObject(q->hThread, INFINITE);
    BOOL ok = !q->err;
    CloseHandle(q->hThread); CloseHandle(q->evNotEmpty); CloseHandle(q->evNotFull);
    DeleteCriticalSection(&q->cs); free(q->buf); free(q);
    return ok;
}

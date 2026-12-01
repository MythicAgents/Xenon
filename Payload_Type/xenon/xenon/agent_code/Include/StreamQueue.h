/* Bounded, nonblocking TCP send queue for Xenon's SOCKS and reverse forwards.
 * Preserve byte order across short sends and WSAEWOULDBLOCK. */
#ifndef XENON_STREAM_QUEUE_H
#define XENON_STREAM_QUEUE_H
#define STREAM_QUEUE_LIMIT (4u * 1024u * 1024u)
#define STREAM_FLUSH_BUDGET 65536u
typedef struct _STREAM_QUEUE { PBYTE Data; SIZE_T Length; SIZE_T Offset; } STREAM_QUEUE;
static VOID StreamClear(STREAM_QUEUE *q)
{
    if (q->Data) LocalFree(q->Data);
    q->Data = NULL; q->Length = 0; q->Offset = 0;
}
static BOOL StreamAppend(STREAM_QUEUE *q, PBYTE data, SIZE_T length)
{
    SIZE_T pending = q->Length - q->Offset;
    PBYTE replacement;
    if (!length) return TRUE;
    if (length > STREAM_QUEUE_LIMIT || pending > STREAM_QUEUE_LIMIT - length) return FALSE;
    replacement = (PBYTE)LocalAlloc(LPTR, pending + length);
    if (!replacement) return FALSE;
    if (pending) memcpy(replacement, q->Data + q->Offset, pending);
    memcpy(replacement + pending, data, length);
    StreamClear(q);
    q->Data = replacement; q->Length = pending + length;
    return TRUE;
}
static BOOL StreamFlush(SOCKET socket, STREAM_QUEUE *q)
{
    SIZE_T budget = STREAM_FLUSH_BUDGET;
    while (q->Offset < q->Length && budget)
    {
        SIZE_T remaining = q->Length - q->Offset;
        int count = (int)(remaining < budget ? remaining : budget);
        int sent = send(socket, (char *)q->Data + q->Offset, count, 0);
        if (sent == SOCKET_ERROR) return WSAGetLastError() == WSAEWOULDBLOCK;
        if (sent == 0) return FALSE;
        q->Offset += sent; budget -= sent;
    }
    if (q->Offset == q->Length) StreamClear(q);
    return TRUE;
}
#endif

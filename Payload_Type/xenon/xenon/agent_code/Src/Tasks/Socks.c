/* Asynchronous GetAddrInfoExW requires Windows 8 / Server 2012 or later.
 * Set the minimum before headers choose their older toolchain defaults. */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0602
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif

#include "Tasks/Socks.h"

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include "Xenon.h"
#include "Package.h"
#include "Parser.h"
#include "Task.h"
#include "Utils.h"
#include "Config.h"

#ifdef INCLUDE_CMD_SOCKS

/**
 * @brief This doesnt really do anything.
 *        It just acknowledges the receipt of the socks command.
 * 
 * @param[in] taskUuid Task's UUID
 * @param[inout] arguments PARSER struct containing task data.
 * @return VOID
 */
VOID Socks(PCHAR taskUuid, PPARSER arguments)
{
    UINT32 nbArg = ParserGetInt32(arguments);

    if (nbArg == 0)
    {
        PackageComplete(taskUuid, NULL);
        return;
    }

    UINT32 Port = ParserGetInt32(arguments);

    _dbg("[SOCKS] Received socks command for port %d", Port);

    PackageComplete(taskUuid, NULL);

    return;
}


/**
 * @brief Find a SOCKS connection by server_id
 * 
 * @param[in] serverId The server_id to search for
 * @return PSOCKS_CONN Pointer to connection or NULL if not found
 */
PSOCKS_CONN SocksFindConnection(UINT32 serverId)
{
    PSOCKS_CONN current = (PSOCKS_CONN)xenonConfig->SocksConnections;
    
    while (current)
    {
        if (current->ServerId == serverId)
        {
            return current;
        }
        current = current->Next;
    }
    
    return NULL;
}


/* These Windows 8 exports are absent from some MinGW header versions. */
WINSOCK_API_LINKAGE INT WSAAPI GetAddrInfoExCancel(LPHANDLE handle);
WINSOCK_API_LINKAGE INT WSAAPI GetAddrInfoExOverlappedResult(LPOVERLAPPED overlapped);

typedef struct _SOCKS_RESOLVER {
    OVERLAPPED Overlapped;
    HANDLE CancelHandle;
    PADDRINFOEXW Result;
    ADDRINFOEXW Hints;
    WCHAR Name[256];
    BOOL Pending;
    BOOL Cancelled;
} SOCKS_RESOLVER, *PSOCKS_RESOLVER;

static UINT32 SocksResolverCount = 0;

/* Cancellation is asynchronous. Retain every API-owned address until its
 * completion event is observed, including when the SOCKS client has gone. */
static BOOL SocksReleaseResolver(PSOCKS_CONN conn, BOOL cancel)
{
    PSOCKS_RESOLVER query = (PSOCKS_RESOLVER)conn->Resolver;
    if (!query) return TRUE;
    if (query->Pending)
    {
        if (cancel && !query->Cancelled)
        {
            query->Cancelled = TRUE;
            GetAddrInfoExCancel(&query->CancelHandle);
        }
        if (WaitForSingleObject(query->Overlapped.hEvent, 0) != WAIT_OBJECT_0)
            return FALSE;
    }
    if (query->Result) FreeAddrInfoExW(query->Result);
    if (query->Overlapped.hEvent) CloseHandle(query->Overlapped.hEvent);
    LocalFree(query);
    conn->Resolver = NULL;
    SocksResolverCount--;
    return TRUE;
}

static VOID SocksConnected(PSOCKS_CONN conn)
{
    BYTE reply[10] = {0x05, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
    conn->Connecting = FALSE;
    conn->Connected = TRUE;
    SocksSendResponse(conn->ServerId, reply, sizeof(reply), FALSE);
}

static BOOL SocksBeginConnect(PSOCKS_CONN conn, struct sockaddr_in *address)
{
    address->sin_port = htons(conn->TargetPort);
    conn->ConnectStarted = GetTickCount();
    if (connect(conn->Socket, (struct sockaddr*)address, sizeof(*address)) == 0)
    {
        SocksConnected(conn);
        return TRUE;
    }
    if (WSAGetLastError() != WSAEWOULDBLOCK) return FALSE;
    conn->Connecting = TRUE;
    return TRUE;
}

/* Never wait on a DNS provider or a TCP handshake in the task/pump thread.
 * Return 0 while pending, 1 when connected, or -1 on failure/deadline. */
static int SocksPollConnect(PSOCKS_CONN conn)
{
    PSOCKS_RESOLVER query = (PSOCKS_RESOLVER)conn->Resolver;
    if (query)
    {
        struct sockaddr_in address = {0};
        PADDRINFOEXW result = NULL;
        if (query->Pending &&
            WaitForSingleObject(query->Overlapped.hEvent, 0) != WAIT_OBJECT_0)
            return (DWORD)(GetTickCount() - conn->ConnectStarted) >=
                SOCKS_DNS_TIMEOUT_SEC * 1000u ? -1 : 0;
        INT status = query->Pending ? GetAddrInfoExOverlappedResult(&query->Overlapped) : 0;
        if (status == 0)
        {
            for (result = query->Result; result; result = result->ai_next)
                if (result->ai_family == AF_INET && result->ai_addr &&
                    result->ai_addrlen >= sizeof(address)) break;
            if (result) memcpy(&address, result->ai_addr, sizeof(address));
        }
        BOOL resolved = result != NULL;
        SocksReleaseResolver(conn, FALSE);
        if (!resolved || !SocksBeginConnect(conn, &address)) return -1;
    }
    if (conn->Connecting)
    {
        fd_set writeSet, errorSet;
        struct timeval timeout = {0};
        FD_ZERO(&writeSet); FD_ZERO(&errorSet);
        FD_SET(conn->Socket, &writeSet); FD_SET(conn->Socket, &errorSet);
        int ready = select(0, NULL, &writeSet, &errorSet, &timeout);
        if (ready == SOCKET_ERROR) return -1;
        if (ready == 0)
            return (DWORD)(GetTickCount() - conn->ConnectStarted) >=
                SOCKS_CONNECT_TIMEOUT_SEC * 1000u ? -1 : 0;
        int error = 0, length = sizeof(error);
        if (FD_ISSET(conn->Socket, &errorSet) || !FD_ISSET(conn->Socket, &writeSet) ||
            getsockopt(conn->Socket, SOL_SOCKET, SO_ERROR, (char*)&error, &length) == SOCKET_ERROR || error)
            return -1;
        SocksConnected(conn);
    }
    return conn->Connected ? 1 : -1;
}

PSOCKS_CONN SocksConnect(UINT32 serverId, PCHAR targetIp, UINT16 targetPort)
{
    WSADATA wsaData;
    u_long mode = 1;
    struct sockaddr_in address = {0};
    PSOCKS_CONN conn = NULL;
    UINT32 pending = 0;
    for (conn = (PSOCKS_CONN)xenonConfig->SocksConnections; conn; conn = conn->Next)
        if (!conn->Connected && ++pending >= SOCKS_MAX_CONNECTING) return NULL;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) return NULL;
    conn = (PSOCKS_CONN)LocalAlloc(LPTR, sizeof(*conn));
    if (!conn) return NULL;
    conn->Socket = WSASocketA(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, 0);
    conn->ServerId = serverId;
    conn->TargetPort = targetPort;
    conn->ConnectStarted = GetTickCount();
    if (conn->Socket == INVALID_SOCKET ||
        ioctlsocket(conn->Socket, FIONBIO, &mode) == SOCKET_ERROR) goto FAILED;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = inet_addr(targetIp);
    if (address.sin_addr.s_addr != INADDR_NONE)
    {
        if (!SocksBeginConnect(conn, &address)) goto FAILED;
    }
    else
    {
        if (SocksResolverCount >= SOCKS_MAX_RESOLVERS) goto FAILED;
        PSOCKS_RESOLVER query = (PSOCKS_RESOLVER)LocalAlloc(LPTR, sizeof(*query));
        if (!query) goto FAILED;
        conn->Resolver = query;
        SocksResolverCount++;
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, targetIp, -1,
                                 query->Name, sizeof(query->Name) / sizeof(WCHAR))) goto FAILED;
        query->Overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!query->Overlapped.hEvent) goto FAILED;
        query->Hints.ai_family = AF_INET;
        query->Hints.ai_socktype = SOCK_STREAM;
        query->Hints.ai_protocol = IPPROTO_TCP;
        INT status = GetAddrInfoExW(query->Name, NULL, NS_DNS, NULL,
                                    &query->Hints, &query->Result, NULL,
                                    &query->Overlapped, NULL, &query->CancelHandle);
        query->Pending = status == WSA_IO_PENDING;
        if (status != 0 && !query->Pending) goto FAILED;
    }
    conn->Next = (PSOCKS_CONN)xenonConfig->SocksConnections;
    xenonConfig->SocksConnections = conn;
    return conn;
FAILED:
    SocksReleaseResolver(conn, TRUE);
    if (conn->Socket != INVALID_SOCKET) closesocket(conn->Socket);
    LocalFree(conn);
    return NULL;
}


/**
 * @brief Remove and cleanup a SOCKS connection by server_id
 * 
 * @param[in] serverId The server_id of the connection to remove
 * @return BOOL TRUE if removed, FALSE if not found
 */
BOOL SocksRemove(UINT32 serverId)
{
    PSOCKS_CONN current = (PSOCKS_CONN)xenonConfig->SocksConnections;
    PSOCKS_CONN prev = NULL;

    while (current)
    {
        if (current->ServerId == serverId)
        {
            _dbg("[SOCKS] Removing connection server_id: %u", serverId);
            current->ShouldExit = TRUE;

            /* Close socket */
            if (current->Socket != INVALID_SOCKET)
            {
                shutdown(current->Socket, SD_BOTH);
                closesocket(current->Socket);
                current->Socket = INVALID_SOCKET;
            }
            StreamClear(&current->Pending);
            if (!SocksReleaseResolver(current, TRUE)) return TRUE;

            /* Update linked list */
            if (prev == NULL)
            {
                xenonConfig->SocksConnections = current->Next;
            }
            else
            {
                prev->Next = current->Next;
            }

            LocalFree(current);
            return TRUE;
        }

        prev = current;
        current = current->Next;
    }

    return FALSE;
}


/**
 * @brief Send SOCKS response data to Mythic
 * 
 * @param[in] serverId The server_id for this response
 * @param[in] data The data to send (can be NULL)
 * @param[in] dataLen Length of data
 * @param[in] exitFlag Whether connection should be closed
 */
VOID SocksSendResponse(UINT32 serverId, PBYTE data, UINT32 dataLen, BOOL exitFlag)
{
    PPackage package = PackageInit(NULL, FALSE);
    
    PackageAddByte(package, SOCKS_DATA);        // BYTE:   Message type
    PackageAddInt32(package, serverId);         // UINT32: server_id
    PackageAddInt32(package, dataLen);          // UINT32: data length
    if (data != NULL && dataLen > 0)
    {
        PackageAddBytes(package, data, dataLen, FALSE);  // BYTES: data
    }
    PackageAddByte(package, exitFlag ? 0x01 : 0x00);     // BYTE: exit flag

    PackageQueue(package);

    _dbg("[SOCKS] Queued response: server_id=%u, len=%u, exit=%d", serverId, dataLen, exitFlag);
}


/**
 * @brief Process incoming SOCKS data from Mythic
 *        This handles the binary SOCKS messages
 * 
 * @param[in] parser Parser containing SOCKS data messages
 */
VOID SocksProcessData(PPARSER parser)
{
    if (parser == NULL || parser->Buffer == NULL)
        return;

    /* First read parameter count (matches pack_parameters format) */
    UINT32 numParams = ParserGetInt32(parser);
    if (numParams == 0)
        return;

    /* Parse: server_id, data_length, data, exit_flag */
    SIZE_T dataLen  = 0;
    UINT32 serverId = ParserGetInt32(parser);
    PBYTE  data     = ParserGetBytes(parser, &dataLen);
    BYTE   exitFlag = ParserGetByte(parser);

    _dbg("[SOCKS] Processing data: server_id=%u, len=%zu, exit=%d", serverId, dataLen, exitFlag);

    /* Find existing connection */
    PSOCKS_CONN conn = SocksFindConnection(serverId);

    /* If no existing connection and we have data, this is a new connection request */
    if (conn == NULL)
    {
        if (exitFlag) return;
        /* Mythic sends SOCKS5 format:
         * Byte 0: Version (0x05)
         * Byte 1: Command (0x01 = CONNECT)
         * Byte 2: Reserved (0x00)
         * Byte 3: Address type (0x01 = IPv4, 0x03 = Domain, 0x04 = IPv6)
         * Then: Address + Port (2 bytes big-endian)
         * Minimum for IPv4: 4 (header) + 4 (IP) + 2 (port) = 10 bytes
        
        /* SOCKS5 error reply template: VER(1) REP(1) RSV(1) ATYP(1) ADDR(4) PORT(2) */
        BYTE errorReply[10] = {0x05, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        
        /* SOCKS5 header is 10 bytes */
        if (dataLen < 10)
        {
            _err("[SOCKS] New connection but insufficient data for target info (got %zu, need 10)", dataLen);
            errorReply[1] = 0x01;  /* General SOCKS server failure */
            SocksSendResponse(serverId, errorReply, sizeof(errorReply), TRUE);
            return;
        }

        /* Parse SOCKS5 header */
        BYTE addrType = data[3];
        PBYTE targetData = data + 4;  // Skip version, command, reserved, address type
        
        PCHAR targetIp = NULL;
        UINT16 targetPort = 0;
        UINT32 headerLen = 0;
        char ipBuffer[256] = {0};
        
        if (addrType == 0x01)  // IPv4
        {
            struct in_addr ipAddr;
            memcpy(&ipAddr, targetData, 4);
            targetIp = inet_ntoa(ipAddr);
            targetPort = ntohs(*(UINT16*)(targetData + 4));
            headerLen = 4 + 4 + 2;  // header + IPv4 + port
        }
        else if (addrType == 0x03)  // Domain name
        {
            BYTE domainLen = targetData[0];
            if (domainLen == 0 || dataLen < (size_t)(4 + 1 + domainLen + 2))
            {
                _err("[SOCKS] Insufficient data for domain name");
                errorReply[1] = 0x01;  // General SOCKS server failure
                SocksSendResponse(serverId, errorReply, sizeof(errorReply), TRUE);
                return;
            }
            memcpy(ipBuffer, targetData + 1, domainLen);
            ipBuffer[domainLen] = '\0';
            targetIp = ipBuffer;
            targetPort = ntohs(*(UINT16*)(targetData + 1 + domainLen));
            headerLen = 4 + 1 + domainLen + 2;  // header + len byte + domain + port
        }
        else if (addrType == 0x04)  // IPv6
        {
            _err("[SOCKS] IPv6 not supported");
            errorReply[1] = 0x08;  // Address type not supported
            SocksSendResponse(serverId, errorReply, sizeof(errorReply), TRUE);
            return;
        }
        else
        {
            _err("[SOCKS] Unknown address type: 0x%02X", addrType);
            errorReply[1] = 0x08;  // Address type not supported
            SocksSendResponse(serverId, errorReply, sizeof(errorReply), TRUE);
            return;
        }

        _dbg("[SOCKS] New connection request to %s:%d", targetIp, targetPort);

        /* Create connection */
        conn = SocksConnect(serverId, targetIp, targetPort);
        if (conn == NULL)
        {
            _err("[SOCKS] Failed to connect to target");
            /* SOCKS5 failure reply format: VER(1) REP(1) RSV(1) ATYP(1) ADDR(4) PORT(2) */
            BYTE failReply[10] = {0x05, 0x05, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
            /* 0x05 = Connection refused */
            SocksSendResponse(serverId, failReply, sizeof(failReply), TRUE);
            return;
        }

        /* Preserve the unsent suffix if the target applies backpressure. */
        data += headerLen;
        dataLen -= headerLen;
    }
    if (conn->ShouldExit) return;
    if (!StreamAppend(&conn->Pending, data, dataLen) ||
        (conn->Connected && !StreamFlush(conn->Socket, &conn->Pending)))
    {
        SocksSendResponse(serverId, NULL, 0, TRUE);
        SocksRemove(serverId);
        return;
    }
    if (exitFlag) conn->ShouldExit = TRUE;
    if (conn->ShouldExit && (!conn->Connected || conn->Pending.Length == 0))
    {
        SocksSendResponse(serverId, NULL, 0, TRUE);
        SocksRemove(serverId);
    }
}


/**
 * @brief Push outbound SOCKS data to Mythic
 *        Called from TaskRoutine() to read from all active SOCKS connections
 *        and queue responses for any data received.
 */
VOID SocksPush()
{
    PSOCKS_CONN current = (PSOCKS_CONN)xenonConfig->SocksConnections;
    BYTE buffer[SOCKS_BUFFER_SIZE];
    UINT32 numReads = 0;

    while ( current != NULL )
    {
        PSOCKS_CONN next = current->Next;
        BOOL shouldRemove = FALSE;

        if (!current->Connected)
        {
            int state = current->ShouldExit ? -1 : SocksPollConnect(current);
            if (state < 0)
            {
                if (!current->ShouldExit)
                {
                    BYTE failure[10] = {0x05, 0x05, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
                    SocksSendResponse(current->ServerId, failure, sizeof(failure), TRUE);
                }
                SocksRemove(current->ServerId);
            }
            if (state <= 0)
            {
                current = next;
                continue;
            }
        }

        if (current->Socket == INVALID_SOCKET || !current->Connected ||
            !StreamFlush(current->Socket, &current->Pending) ||
            (current->ShouldExit && current->Pending.Length == 0))
        {
            SocksSendResponse(current->ServerId, NULL, 0, TRUE);
            shouldRemove = TRUE;
        }
        else if (numReads < MAX_SOCKS_READS_PER_LOOP)
        {
            /* Nonblocking recv also observes FIN when FIONREAD would be zero. */
            int bytesRead = recv(current->Socket, (char*)buffer, sizeof(buffer), 0);
            if (bytesRead > 0)
            {
                SocksSendResponse(current->ServerId, buffer, bytesRead, FALSE);
                numReads++;
            }
            else if (bytesRead == 0 || WSAGetLastError() != WSAEWOULDBLOCK)
            {
                SocksSendResponse(current->ServerId, NULL, 0, TRUE);
                shouldRemove = TRUE;
            }
        }

        if ( shouldRemove )
        {
            SocksRemove(current->ServerId);
        }

        current = next;
    }
}

#endif  // INCLUDE_CMD_SOCKS

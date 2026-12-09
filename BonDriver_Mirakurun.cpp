#include <new>
#include <string>
#include <stdexcept>
#include <strsafe.h>

#include "BonDriver_Mirakurun.h"

#ifdef ENABLE_MMT4K
#include "mmtsRecorder.h"
#endif

#pragma comment(lib, "ws2_32.lib")

//////////////////////////////////////////////////////////////////////
// 定数定義
//////////////////////////////////////////////////////////////////////

#define BITRATE_CALC_TIME	500		//ms

// ミューテックス名
#define MUTEX_NAME			TEXT(TUNER_NAME)

// FIFOバッファ設定
// 8K(MMT/TLV)チャンネルはGR/BS/BS4Kより実効ビットレートがかなり高いため、
// 想定ピークレートを128Mbps相当に引き上げ、バッファ長も8秒分に増やした
#define ASYNCBUFFTIME		8											// バッファ長 = 8秒
#define ASYNCBUFF_ASSUMED_BPS	( 128 * 1024 * 1024 / 8 )				// 想定ピークレート(バイト/秒) = 128Mbps
#define ASYNCBUFFSIZE		( ASYNCBUFF_ASSUMED_BPS / TSDATASIZE * ASYNCBUFFTIME )
#define MAX_MMT_OUTPUT_QUEUE_BYTES	( 64UL * 1024UL * 1024UL )		// MMT変換済みキュー上限(64MB)

#define REQRESERVNUM		8				// 非同期リクエスト予約数 //before 16
#define REQPOLLINGWAIT		20				// 非同期リクエストポーリング間隔(ms) //before 10

// 非同期リクエスト状態
#define IORS_IDLE			0x00			// リクエスト空
#define IORS_BUSY			0x01			// リクエスト受信中
#define IORS_RECV			0x02			// 受信完了、ストア待ち

// サーバー(Mirakurun)がチューナーを同一デバイスで使い回す場合、新チャンネルの
// 応答を返す前に旧プロセスの終了待ち+チューナーの物理ロック/デスクランブル
// 鍵同期を同期的に行うため、応答まで数秒〜(実測でBS4K最大8秒程度)かかることが
// ある。この間サーバーは接続を保持したまま無応答になるだけで拒否したわけでは
// ないため、途中で見切って新規接続を張り直すと、サーバー側では前の要求が
// 中断されたと判断されて後始末が再度走った上、TLVFilterの同期もやり直しになり
// かえって遅くなる(実測: 見切って再接続すると合計約2.5秒余分にかかった)。
// TVTest(LibISDB)側のBonDriver応答待ちタイムアウトは10秒固定でこちらからは
// 変更できないため、タイムアウト値を伸ばす調整は際限のないいたちごっこになる。
// そのため接続を張り直すリトライはやめ、1回の接続で(それより十分長く)待ち続ける。
#define HTTP_STATUS_TIMEOUT_MS			30000			// HTTPステータス受信タイムアウト(ms)


//////////////////////////////////////////////////////////////////////
// Tools
//////////////////////////////////////////////////////////////////////

// CRITICAL_SECTIONのRAIIガード(途中returnの多い関数でも確実にLeaveする)
class CAutoLock
{
public:
	explicit CAutoLock(CRITICAL_SECTION &cs) : m_cs(cs) { ::EnterCriticalSection(&m_cs); }
	~CAutoLock() { ::LeaveCriticalSection(&m_cs); }
	CAutoLock(const CAutoLock &) = delete;
	CAutoLock &operator=(const CAutoLock &) = delete;
private:
	CRITICAL_SECTION &m_cs;
};

// u8string -> wstring
std::wstring utf8_to_wstring(const std::u8string& utf8)
{
	int buf_size = ::MultiByteToWideChar(CP_UTF8, 0, (const char*)utf8.data(), -1, NULL, 0);// NULL文字を含むサイズ

	if (buf_size > 0)
	{
		std::wstring ret(buf_size - 1, '\0');

		// C++20から*(data()+size())をNULL文字で上書きすることが認められる
		if (::MultiByteToWideChar(CP_UTF8, 0, (const char*)utf8.data(), -1, ret.data(), buf_size) == buf_size) return ret;
	}
	return std::wstring();
}

// type名がg_MmtTypesに含まれるか(MMT/TLV=4K/8Kチャンネルかどうか)
static bool is_mmt_type(const std::string& type)
{
	return std::ranges::find(g_MmtTypes, type) != g_MmtTypes.end();
}

// url 生成
std::string make_channel_url(DWORD space, DWORD ch, int decode, json& data, bool* pIsMmt = nullptr)
{
	std::string url;


	if (pIsMmt) *pIsMmt = false;

	if (space < g_SpaceTypes.size() && ch < g_SpaceTypes[space].channel_indices.size())
	{
		const auto index = g_SpaceTypes[space].channel_indices[ch];

		if (data.is_array() && index < data.size() && data[index].is_object())
		{
			const auto& ch_json = data[index];
			const auto sid_it = ch_json.find("serviceId");
			if (sid_it == ch_json.end()) // channels mode
			{
				const auto type_it = ch_json.find("type");
				if (type_it != ch_json.end() && type_it->is_string())
				{
					std::string type = type_it->get<std::string>();
					bool isMmt = is_mmt_type(type);
					if (pIsMmt) *pIsMmt = isMmt;
					int effectiveDecode = isMmt ? 0 : decode;

					const auto channel_it = ch_json.find("channel");
					if (channel_it != ch_json.end() && channel_it->is_string()) // channelは文字列
					{
						url = "/api/channels/" + type + "/" + channel_it->get<std::string>() + "/stream?decode=" + std::to_string(effectiveDecode);
					}
				}
			}
			else // services mode
			{
				const auto detail_it = ch_json.find("channel");
				if (detail_it != ch_json.end() && detail_it->is_object())
				{
					const auto& channel_detail = *detail_it;
					const auto type_it = channel_detail.find("type");
					if (type_it != channel_detail.end() && type_it->is_string())
					{
						std::string type = type_it->get<std::string>();
						bool isMmt = is_mmt_type(type);
						if (pIsMmt) *pIsMmt = isMmt;
						int effectiveDecode = isMmt ? 0 : decode;

						const auto channel_it = channel_detail.find("channel");
						if (channel_it != channel_detail.end() && channel_it->is_string()) // channelは文字列
						{
							std::string channel = channel_it->get<std::string>();

							if (sid_it->is_number())
							{
								url = "/api/channels/" + type + "/" + channel + "/services/" + std::to_string(sid_it->get<int>()) + "/stream?decode=" + std::to_string(effectiveDecode);
							}
						}
					}
				}
			}
		}
	}
#ifdef _DEBUG
	char szDebugOut[256];
	::StringCbPrintfA(szDebugOut, _countof(szDebugOut), "%s: make_channel_url() url = %s\n", TUNER_NAME, url.c_str());
	::OutputDebugStringA(szDebugOut);
#endif
	return url;
}

// ヘッダだけを消費し、同時に到着したストリーム本体をソケットに残す。
static bool RecvHttpStatusCode(SOCKET sock, int &statusCode, DWORD dwTimeoutMs)
{
	statusCode = 0;
	DWORD oldTimeout = 0;
	int timeoutLen = sizeof(oldTimeout);
	if (::getsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&oldTimeout, &timeoutLen) != 0) return false;
	const ULONGLONG deadline = ::GetTickCount64() + dwTimeoutMs;
	auto receive = [&](char *buf, int length, int flags) {
		const ULONGLONG now = ::GetTickCount64();
		if (now >= deadline) return SOCKET_ERROR;
		const DWORD remaining = (DWORD)(deadline - now);
		if (::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&remaining, sizeof(remaining)) != 0) return SOCKET_ERROR;
		return recv(sock, buf, length, flags);
	};
	std::string header;
	char buf[4096];
	bool complete = false;
	while (header.size() < 16384) {
		const int n = receive(buf, (int)(std::min)(sizeof(buf), 16384 - header.size()), MSG_PEEK);
		if (n <= 0) break;
		const std::string candidate = header + std::string(buf, n);
		const size_t end = candidate.find("\r\n\r\n");
		int left = end == std::string::npos ? n : (int)(end + 4 - header.size());
		while (left > 0) {
			const int consumed = receive(buf, left, 0);
			if (consumed <= 0) break;
			header.append(buf, consumed);
			left -= consumed;
		}
		if (left != 0) break;
		if (end != std::string::npos) { complete = true; break; }
	}
	::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&oldTimeout, sizeof(oldTimeout));
	if (!complete) return false;
	const size_t space = header.find(' ');
	if (space == std::string::npos) return false;
	statusCode = atoi(header.c_str() + space + 1);
	return statusCode != 0;
}

// タイムアウト付きでTCP接続する
static SOCKET ConnectWithTimeout(const struct addrinfo *ai, DWORD dwTimeoutMs)
{
	SOCKET sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
	if (sock == INVALID_SOCKET) {
		return INVALID_SOCKET;
	}

	// 非ブロッキングにしてconnect()の待ち時間を自前で制御する
	u_long nonBlocking = 1;
	::ioctlsocket(sock, FIONBIO, &nonBlocking);

	bool connected = false;
	if (connect(sock, ai->ai_addr, (int)ai->ai_addrlen) == 0) {
		connected = true;
	} else if (WSAGetLastError() == WSAEWOULDBLOCK) {
		fd_set writeSet, exceptSet;
		FD_ZERO(&writeSet);
		FD_ZERO(&exceptSet);
		FD_SET(sock, &writeSet);
		FD_SET(sock, &exceptSet);

		timeval tv;
		tv.tv_sec = dwTimeoutMs / 1000;
		tv.tv_usec = (dwTimeoutMs % 1000) * 1000;

		if (select(0, NULL, &writeSet, &exceptSet, &tv) > 0 && FD_ISSET(sock, &writeSet)) {
			int soError = 0;
			int len = sizeof(soError);
			if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&soError, &len) == 0 && soError == 0) {
				connected = true;
			}
		}
	}

	// ブロッキングに戻す
	nonBlocking = 0;
	::ioctlsocket(sock, FIONBIO, &nonBlocking);

	if (!connected) {
		closesocket(sock);
		return INVALID_SOCKET;
	}

	return sock;
}

// 数値フィールド全体を検証する。符号、不正文字、桁あふれを受け付けない。
static bool ParseHttpSize(std::string value, unsigned base, size_t &result)
{
	const size_t first = value.find_first_not_of(" 	");
	if (first == std::string::npos) return false;
	value = value.substr(first, value.find_last_not_of(" 	") - first + 1);
	result = 0;
	for (unsigned char c : value) {
		unsigned digit = c >= '0' && c <= '9' ? c - '0' :
			c >= 'a' && c <= 'f' ? c - 'a' + 10 :
			c >= 'A' && c <= 'F' ? c - 'A' + 10 : base;
		if (digit >= base || result > (SIZE_MAX - digit) / base) return false;
		result = result * base + digit;
	}
	return true;
}

static bool DecodeHttpBody(const std::string &header, std::string &body)
{
	std::string lower = header;
	std::transform(lower.begin(), lower.end(), lower.begin(),
		[](char c) { return (char)tolower((unsigned char)c); });
	auto field = [&](const char *name, std::string &value) {
		const std::string key = std::string("\r\n") + name + ":";
		const size_t start = lower.find(key);
		if (start == std::string::npos) return false;
		const size_t end = lower.find("\r\n", start + key.size());
		value = lower.substr(start + key.size(), end == std::string::npos ? end : end - start - key.size());
		return true;
	};
	std::string encoding;
	if (field("transfer-encoding", encoding)) {
		const size_t first = encoding.find_first_not_of(" 	");
		if (first == std::string::npos || encoding.substr(first, encoding.find_last_not_of(" 	") - first + 1) != "chunked") return false;
		std::string decoded;
		size_t pos = 0;
		for (;;) {
			const size_t eol = body.find("\r\n", pos);
			if (eol == std::string::npos) return false;
			const std::string line = body.substr(pos, eol - pos);
			size_t size;
			if (!ParseHttpSize(line.substr(0, line.find(';')), 16, size)) return false;
			pos = eol + 2;
			if (size == 0) {
				// 最終チャンクの後には空行、またはトレーラと空行が必要。
				for (;;) {
					const size_t trailerEnd = body.find("\r\n", pos);
					if (trailerEnd == std::string::npos) return false;
					if (trailerEnd == pos) { body.swap(decoded); return true; }
					const size_t colon = body.find(':', pos);
					if (colon == std::string::npos || colon >= trailerEnd) return false;
					pos = trailerEnd + 2;
				}
			}
			if (size > body.size() - pos || body.size() - pos - size < 2 || body.compare(pos + size, 2, "\r\n") != 0) return false;
			decoded.append(body, pos, size);
			pos += size + 2;
		}
	}
	std::string lengthValue;
	if (field("content-length", lengthValue)) {
		size_t length;
		if (!ParseHttpSize(lengthValue, 10, length) || body.size() < length) return false;
		body.resize(length);
	}
	return true;
}

static bool SendAll(SOCKET sock, const char *data, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		const int n = send(sock, data + sent, static_cast<int>(len - sent), 0);
		if (n <= 0) return false;
		sent += static_cast<size_t>(n);
	}
	return true;
}

static std::string FormatHostHeader(const char *host, const char *port)
{
	std::string h(host);
	if (h.find(':') != std::string::npos && (h.empty() || h.front() != '[')) {
		h = "[" + h + "]";
	}
	return h + ":" + std::string(port);
}

// MirakurunのAPIにHTTP GETし、ステータスコードとボディを得る
// (チャンネル一覧の取得にだけ使う小さなクライアント。ストリームの受信はこれを通さず、
//  SetChannel()が直接ソケットを読む)
// 戻り値: 完全な応答を受信・解釈できたらtrue。HTTPエラーはstatusCodeで判断する。
static bool HttpGet(const std::string &path, int &statusCode, std::string &body,
                    DWORD dwConnectTimeoutMs = 10000, DWORD dwIoTimeoutMs = 30000)
{
	// 壊れた応答でメモリを食い潰さないための上限
	const size_t MAX_RESPONSE_SIZE = 64 * 1024 * 1024;

	statusCode = 0;
	body.clear();

	// IPv6/IPv4の候補をすべて受け取り、順に接続を試す
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;
	hints.ai_flags = AI_NUMERICSERV;
	if (getaddrinfo(g_ServerHost, g_ServerPort, &hints, &res) != 0) {
		return false;
	}

	SOCKET sock = INVALID_SOCKET;
	for (const struct addrinfo *ai = res; ai; ai = ai->ai_next) {
		sock = ConnectWithTimeout(ai, dwConnectTimeoutMs);
		if (sock != INVALID_SOCKET) {
			break;
		}
	}
	freeaddrinfo(res);

	if (sock == INVALID_SOCKET) {
		return false;
	}

	::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&dwIoTimeoutMs, sizeof(dwIoTimeoutMs));
	::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&dwIoTimeoutMs, sizeof(dwIoTimeoutMs));

	// HTTP/1.0 + Connection: close なので、応答は接続が閉じるまで読めばよい
	const std::string request = "GET " + path + " HTTP/1.0\r\n"
		"Host: " + FormatHostHeader(g_ServerHost, g_ServerPort) + "\r\n"
		"User-Agent: " TUNER_NAME "\r\n"
		"Accept: application/json\r\n"
		"Accept-Encoding: identity\r\n"
		"Connection: close\r\n"
		"\r\n";

	if (!SendAll(sock, request.data(), request.size())) {
		closesocket(sock);
		return false;
	}

	std::string response;
	char buf[8192];
	for (;;) {
		int n = recv(sock, buf, sizeof(buf), 0);
		if (n == 0) break;
		if (n < 0) {
			closesocket(sock);
			return false;
		}
		response.append(buf, n);
		if (response.size() > MAX_RESPONSE_SIZE) {
			closesocket(sock);
			return false;
		}
	}
	closesocket(sock);

	// ヘッダとボディに分ける
	size_t headerEnd = response.find("\r\n\r\n");
	if (headerEnd == std::string::npos) {
		return false;
	}
	const std::string header = response.substr(0, headerEnd);
	body = response.substr(headerEnd + 4);

	// ステータスライン("HTTP/1.1 200 OK")
	size_t sp = header.find(' ');
	if (sp == std::string::npos) {
		return false;
	}
	statusCode = atoi(header.c_str() + sp + 1);
	if (statusCode == 0) {
		return false;
	}

	if (!DecodeHttpBody(header, body)) {
		body.clear();
		return false;
	}
	return true;
}


static int Init(HMODULE hModule)
{
	const DWORD dwPathLen = ::GetModuleFileNameA(hModule, g_IniFilePath, _countof(g_IniFilePath));
	if (dwPathLen == 0 || dwPathLen >= _countof(g_IniFilePath)) return -1;

	char* pSep = strrchr(g_IniFilePath, '\\');
	char* pSlash = strrchr(g_IniFilePath, '/');
	if (pSlash && (!pSep || pSlash > pSep)) pSep = pSlash;
	char* p = strrchr(pSep ? pSep + 1 : g_IniFilePath, '.');
	if (!p) return -1;
	p++;
	const size_t remaining = _countof(g_IniFilePath) - static_cast<size_t>(p - g_IniFilePath);
	if (remaining < sizeof("ini")) return -1;
	strcpy_s(p, remaining, "ini");

	HANDLE hFile = ::CreateFileA(g_IniFilePath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hFile == INVALID_HANDLE_VALUE) return -2;
	
	::CloseHandle(hFile);

	::GetPrivateProfileStringA("GLOBAL", "SERVER_HOST", "localhost", g_ServerHost, _countof(g_ServerHost), g_IniFilePath);
	::GetPrivateProfileStringA("GLOBAL", "SERVER_PORT", "8888", g_ServerPort, _countof(g_ServerPort), g_IniFilePath);

	g_DecodeB25 = ::GetPrivateProfileIntA("GLOBAL", "DECODE_B25", 0, g_IniFilePath);
	g_Priority = ::GetPrivateProfileIntA("GLOBAL", "PRIORITY", 0, g_IniFilePath);
	g_Service_Split = ::GetPrivateProfileIntA("GLOBAL", "SERVICE_SPLIT", 0, g_IniFilePath);

	{
		char szMmtTypes[256];
		::GetPrivateProfileStringA("GLOBAL", "MMT_TYPES", "BS4K", szMmtTypes, _countof(szMmtTypes), g_IniFilePath);
		g_MmtTypes.clear();
		char* pCtx = nullptr;
		for (char* p = strtok_s(szMmtTypes, ",", &pCtx); p; p = strtok_s(nullptr, ",", &pCtx)) {
			while (*p == ' ' || *p == '\t') p++;
			size_t len = strlen(p);
			while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
			if (len > 0) {
				g_MmtTypes.emplace_back(p, len);
			}
		}
	}

#ifdef ENABLE_MMT4K
	::GetPrivateProfileStringA("MMT4K", "SMARTCARD_READER_NAME", "", g_Mmt4kSmartCardReaderName, _countof(g_Mmt4kSmartCardReaderName), g_IniFilePath);
	::GetPrivateProfileStringA("MMT4K", "CASPROXY_SERVER", "", g_Mmt4kCasProxyServer, _countof(g_Mmt4kCasProxyServer), g_IniFilePath);
	::GetPrivateProfileStringA("MMT4K", "CUSTOM_WINSCARD_DLL", "", g_Mmt4kCustomWinscardDLL, _countof(g_Mmt4kCustomWinscardDLL), g_IniFilePath);
	g_Mmt4kConvertResolutionGaiji = ::GetPrivateProfileIntA("MMT4K", "CONVERT_RESOLUTION_GAIJI", 1, g_IniFilePath);
	g_Mmt4kUseSmartCard = ::GetPrivateProfileIntA("MMT4K", "USE_SMARTCARD", 0, g_IniFilePath);
#endif

	g_MagicPacket_Enable = ::GetPrivateProfileIntA("GLOBAL", "MAGICPACKET_ENABLE", 0, g_IniFilePath);

	if (g_MagicPacket_Enable) {
		::GetPrivateProfileStringA("GLOBAL", "MAGICPACKET_TARGETMAC", "00:00:00:00:00:00", g_MagicPacket_TargetMAC, _countof(g_MagicPacket_TargetMAC), g_IniFilePath);
		if (strlen(g_MagicPacket_TargetMAC) != 17) {
			return -2;
		}

		for (int i = 0; i < 6; i++) {
			if (i < 5 && g_MagicPacket_TargetMAC[i * 3 + 2] != ':' && g_MagicPacket_TargetMAC[i * 3 + 2] != '-') {
				return -2;
			}
			BYTE b = 0;
			char *p = &g_MagicPacket_TargetMAC[i * 3];
			for (int j = 0; j < 2; j++) {
				if ('0' <= *p && *p <= '9')
					b = b * 0x10 + (*p - '0');
				else if ('A' <= *p && *p <= 'F')
					b = b * 0x10 + (*p - 'A' + 10);
				else if ('a' <= *p && *p <= 'f')
					b = b * 0x10 + (*p - 'a' + 10);
				else
					return -2;
				p++;
			}
			g_MagicPacket_TargetMAC[i] = b;
		}

		::GetPrivateProfileStringA("GLOBAL", "MAGICPACKET_TARGETIP", "0.0.0.0", g_MagicPacket_TargetIP, _countof(g_MagicPacket_TargetIP), g_IniFilePath);
	}

	return 0;
}

// ワーカースレッドはそれぞれDLLの参照を1つ持ち、FreeLibraryAndExitThread()で
// 返して終わる。ワーカーが動いている間はDLLがアンロードされない(=DllMainの
// DLL_PROCESS_DETACHに来ない)ので、CloseTuner()がローダーロックを握ったまま
// ワーカーの終了を待つことはない(終了するスレッドもローダーロックを要するため、
// 待てばデッドロックする)。
struct WorkerStart {
	LPTHREAD_START_ROUTINE proc;
	LPVOID param;
	HMODULE module;
};

static DWORD WINAPI WorkerTrampoline(LPVOID pParam)
{
	const WorkerStart start = *static_cast<WorkerStart *>(pParam);
	delete static_cast<WorkerStart *>(pParam);
	const DWORD result = start.proc(start.param);
	::FreeLibraryAndExitThread(start.module, result);
}

static HANDLE StartWorker(LPTHREAD_START_ROUTINE proc, LPVOID param)
{
	HMODULE module = NULL;
	if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			reinterpret_cast<LPCWSTR>(&WorkerTrampoline), &module)) {
		return NULL;
	}
	WorkerStart *start = new (std::nothrow) WorkerStart{proc, param, module};
	HANDLE thread = start ? ::CreateThread(NULL, 0UL, WorkerTrampoline, start, 0, NULL) : NULL;
	if (!thread) {
		delete start;
		::FreeLibrary(module);
	}
	return thread;
}

BOOL APIENTRY DllMain(HINSTANCE hModule, DWORD fdwReason, LPVOID lpReserved)
{
	switch (fdwReason) {
		case DLL_PROCESS_ATTACH:
			if (Init(hModule) != 0) {
				return FALSE;
			}
			// モジュールハンドル保存
			CBonTuner::m_hModule = hModule;
			break;

		case DLL_PROCESS_DETACH:
			// 未開放の場合はインスタンス開放。プロセス終了時(lpReserved != NULL)は
			// 他のスレッドがOSに強制終了された後で、ロックを握ったまま消えた
			// ワーカーがありうる。後始末はOSに任せ、ここでは何もしない。
			if (CBonTuner::m_pThis && lpReserved == NULL) {
				CBonTuner::m_pThis->Release();
			}
			break;
	}

	return TRUE;
}

inline ULONGLONG DiffTime(ULONGLONG BeginTime, ULONGLONG EndTime)
{
	if (BeginTime <= EndTime)
		return EndTime-BeginTime;
	return (ULLONG_MAX-BeginTime)+EndTime+1ULL;
}


//////////////////////////////////////////////////////////////////////
// インスタンス生成メソッド
//////////////////////////////////////////////////////////////////////

extern "C" __declspec(dllexport) IBonDriver * CreateBonDriver()
{
	// スタンス生成(既存の場合はインスタンスのポインタを返す)
	return (CBonTuner::m_pThis)? CBonTuner::m_pThis : ((IBonDriver *) new CBonTuner);
}

#ifdef ENABLE_MMT4K
//////////////////////////////////////////////////////////////////////
// MMTS保存 (Write_MMTSプラグインからの呼び出し用エクスポート)
// dantto4kが公開しているものと同一シグネチャ。EDCBがWrite_MMTSプラグインと
// 本DLLを同一プロセスにロードしている場合、MMT/TLV(4K/8K)チャンネルの
// 受信streamを復号(ACASデスクランブル解除)のみ行ったままの.mmtsとして直接保存する。
//
// dantto4kと違い本DLLはGR/BS/CS等の通常のTSチャンネルも扱うため、
// 「今このDLLがMMT/TLVを出力しているか」をIsMmtsRecordingAvailable()で
// Write_MMTS側に伝える。これがFALSEのときWrite_MMTSは通常の.ts保存に
// フォールバックする(この関数が無いDLL=MMT/TLV専用のdantto4kは常に可用扱い)。
//////////////////////////////////////////////////////////////////////

extern "C" __declspec(dllexport) BOOL WINAPI IsMmtsRecordingAvailable()
{
	CBonTuner *pThis = CBonTuner::m_pThis;
	return (pThis != NULL && pThis->IsMmtStreamActive()) ? TRUE : FALSE;
}

extern "C" __declspec(dllexport) BOOL WINAPI StartMmtsRecording(const wchar_t* path, BOOL overwrite, DWORD* sessionId)
{
	if (sessionId == nullptr) {
		return FALSE;
	}
	uint32_t id = 0;
	if (!MmtsRecorder::Start(path, overwrite != FALSE, &id)) {
		return FALSE;
	}
	*sessionId = id;
	return TRUE;
}

extern "C" __declspec(dllexport) void WINAPI StopMmtsRecording(DWORD sessionId)
{
	MmtsRecorder::Stop(sessionId);
}

extern "C" __declspec(dllexport) BOOL WINAPI GetMmtsRecordingStatus(DWORD sessionId, DWORD* actualMode, BOOL* failed, BOOL* fallbackUsed)
{
	uint32_t mode = 0;
	bool statusFailed = false;
	bool statusFallbackUsed = false;
	if (!MmtsRecorder::GetStatus(sessionId, &mode, &statusFailed, &statusFallbackUsed)) {
		return FALSE;
	}
	if (actualMode) {
		*actualMode = mode;
	}
	if (failed) {
		*failed = statusFailed ? TRUE : FALSE;
	}
	if (fallbackUsed) {
		*fallbackUsed = statusFallbackUsed ? TRUE : FALSE;
	}
	return TRUE;
}
#endif // ENABLE_MMT4K


//////////////////////////////////////////////////////////////////////
// 構築/消滅
//////////////////////////////////////////////////////////////////////

// 静的メンバ初期化
CBonTuner * CBonTuner::m_pThis = NULL;
HINSTANCE CBonTuner::m_hModule = NULL;

CBonTuner::CBonTuner()
	: m_bTunerOpen(FALSE)
	, m_bWsaInit(false)
	, m_hMutex(NULL)
	, m_pIoReqBuff(NULL)
	, m_pIoPushReq(NULL)
	, m_pIoPopReq(NULL)
	, m_pIoGetReq(NULL)
	, m_dwBusyReqNum(0UL)
	, m_dwReadyReqNum(0UL)
	, m_hPushIoThread(NULL)
	, m_hPopIoThread(NULL)
	, m_hOnStreamEvent(NULL)
	, m_dwCurSpace(0UL)
	, m_dwCurChannel(0xFFFFFFFFUL)
	, m_sock(INVALID_SOCKET)
	, m_fBitRate(0.0f)
	, m_u64RecvBytes(0ULL)
	, m_u64LastCalcTick(0ULL)
{
	m_pThis = this;

	// クリティカルセクション初期化
	::InitializeCriticalSection(&m_CriticalSection);
	::InitializeCriticalSection(&m_ChannelLock);
#ifdef ENABLE_MMT4K
	::InitializeCriticalSection(&m_MmtLock);
#endif

	// Winsock初期化
	// (チャンネル一覧の取得でもソケットを使うので、InitChannel()より前に行う。
	//  DllMainからではなくCreateBonDriver()経由で呼ばれるので、ここで初期化してよい)
	WSADATA stWsa;
	m_bWsaInit = (WSAStartup(MAKEWORD(2, 2), &stWsa) == 0);

	//Initialize channel
	InitChannel();
}

CBonTuner::~CBonTuner()
{
	m_pThis = NULL;

	// 開かれてる場合は閉じる
	CloseTuner();

	// クリティカルセクション削除
	::DeleteCriticalSection(&m_CriticalSection);
	::DeleteCriticalSection(&m_ChannelLock);
#ifdef ENABLE_MMT4K
	::DeleteCriticalSection(&m_MmtLock);
#endif

	// Winsock終了
	if (m_bWsaInit) {
		WSACleanup();
	}
}

void CBonTuner::InitChannel()
{
	size_t elem_num = 0;

	GetApiChannels(g_Channel_JSON, g_Service_Split);

	g_SpaceTypes.clear();

	for (const auto& i : g_Channel_JSON)
	{
		std::u8string type_name;

		// チューナ空間名を取得
		if (i.is_object())
		{
			if (!i.contains("serviceId")) // channels mode
			{
				const auto type_it = i.find("type");
				if (type_it != i.end() && type_it->is_string())
				{
					const std::string s = type_it->get<std::string>();
					type_name.assign(reinterpret_cast<const char8_t *>(s.data()), s.size());
				}
			}
			else // services mode
			{
				const auto ch_it = i.find("channel");
				if (ch_it != i.end() && ch_it->is_object())
				{
					const auto type_it = ch_it->find("type");
					if (type_it != ch_it->end() && type_it->is_string())
					{
						const std::string s = type_it->get<std::string>();
						type_name.assign(reinterpret_cast<const char8_t *>(s.data()), s.size());
					}
				}
			}
		}

		// typeが取得できないチャンネルは空間に含めずスキップする(elem_numは
		// g_Channel_JSON内の実インデックスなので、スキップした場合も必ず
		// インクリメントする)
		if (!type_name.empty())
		{
			auto it = std::ranges::find_if(g_SpaceTypes, [&](auto& e) { return e.name == type_name; });
			if (it == g_SpaceTypes.end())// 同チューナ空間名が見つからない場合要素を追加
			{
				it = g_SpaceTypes.insert(g_SpaceTypes.end(), TSpaceType{ type_name, {} });
			}
			(*it).channel_indices.push_back(elem_num);
		}
		elem_num++;
	}
}

const BOOL CBonTuner::OpenTuner()
{
	if (!m_bTunerOpen) {
		if (!m_bWsaInit) {
			// コンストラクタで失敗していた場合はここでやり直す
			WSADATA stWsa;
			m_bWsaInit = (WSAStartup(MAKEWORD(2, 2), &stWsa) == 0);
			if (!m_bWsaInit) {
				return FALSE;
			}
		}
		if (g_MagicPacket_Enable) {
			char magicpacket[102];
			memset(&magicpacket, 0xff, sizeof(magicpacket));
			for (int i = 0; i < 16; i++) {
				memcpy(&magicpacket[i * 6 + 6], g_MagicPacket_TargetMAC, 6);
			}
			SOCKET s = socket(PF_INET, SOCK_DGRAM, 0);
			if (s == INVALID_SOCKET) {
				return FALSE;
			}
			BOOL bBroadcast = TRUE;
			::setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&bBroadcast, sizeof(bBroadcast));
			SOCKADDR_IN addr{};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(9);
			addr.sin_addr.S_un.S_addr = inet_addr(g_MagicPacket_TargetIP);

			sendto(s, magicpacket, sizeof(magicpacket), 0, (LPSOCKADDR)&addr, sizeof(addr));
			closesocket(s);

			ULONGLONG LastTime = ::GetTickCount64();
			int countdown = 0;
			for (countdown = 0; countdown < MAGICPACKET_WAIT_SECONDS; countdown++) {
				try {
					struct addrinfo hints;
					struct addrinfo* res = NULL;
					struct addrinfo* ai;

					memset(&hints, 0, sizeof(hints));
					hints.ai_family = AF_UNSPEC;
					hints.ai_socktype = SOCK_STREAM;
					hints.ai_protocol = IPPROTO_TCP;
					hints.ai_flags = AI_NUMERICSERV;
					if (getaddrinfo(g_ServerHost, g_ServerPort, &hints, &res) != 0) {
						throw 1UL;
					}

					SOCKET probeSock = INVALID_SOCKET;
					for (ai = res; ai; ai = ai->ai_next) {
						probeSock = ConnectWithTimeout(ai, 5000);
						if (probeSock != INVALID_SOCKET) {
							break;
						}
					}
					freeaddrinfo(res);

					if (probeSock == INVALID_SOCKET) {
						TCHAR szDebugOut[128];
						::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::OpenTuner() connection error %d\n"), TEXT(TUNER_NAME), WSAGetLastError());
						::OutputDebugString(szDebugOut);
						throw 1UL;
					}

					const char serverRequest[] = "GET / HTTP/1.0\r\n\r\n";
					const bool bSent = SendAll(probeSock, serverRequest, sizeof(serverRequest) - 1);
					closesocket(probeSock);
					if (!bSent) {
						TCHAR szDebugOut[128];
						::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::OpenTuner() send error %d\n"), TEXT(TUNER_NAME), WSAGetLastError());
						::OutputDebugString(szDebugOut);
						throw 1UL;
					}
					// Success
					break;
				}
				catch (const DWORD dwErrorStep) {
					if (::GetTickCount64() - LastTime > (MAGICPACKET_WAIT_SECONDS * 1000)) {
						TCHAR szDebugOut[1024];
						::wsprintf(szDebugOut, TEXT("TimeOut\n"));
						::OutputDebugString(szDebugOut);
						return FALSE;
					}
					// エラー発生
					TCHAR szDebugOut[1024];
					::StringCbPrintf(szDebugOut, _countof(szDebugOut),  TEXT("%s: CBonTuner::OpenTuner() dwErrorStep = %lu\n)"), TEXT(TUNER_NAME), dwErrorStep);
					::OutputDebugString(szDebugOut);
					Sleep(1000);
				}
			}

			if (countdown >= MAGICPACKET_WAIT_SECONDS) {
				// Failed
				return FALSE;
			}
		}

		// DLLロード時(コンストラクタ)にMirakurunへ繋がらずチャンネル一覧が
		// 空のままなら取得し直す。これをしないとDLLを読み込み直すまで
		// 一切開けなくなる。マジックパケットでサーバーを起こした場合も
		// ここで初めて取得できる
		if (g_SpaceTypes.empty()) {
			InitChannel();
			if (g_SpaceTypes.empty()) {
				return FALSE;
			}
		}

		m_bTunerOpen = TRUE;
	}

	//return SetChannel(0UL,0UL);
	
	return TRUE;
}

void CBonTuner::CloseTuner()
{
	CAutoLock lock(m_ChannelLock);
	CloseStream();
	m_bTunerOpen = false;
}

void CBonTuner::CloseStream()
{
	// SetChannel()/CloseTuner()の多重呼び出しを排他する
	// (同一スレッドからSetChannel()経由で再入した場合はCRITICAL_SECTIONの
	//  性質上ブロックしない)
	CAutoLock lock(m_ChannelLock);

#ifdef ENABLE_MMT4K
	// これ以降MMT/TLVは出力しない。SetChannel()から再入した場合は、
	// 新しいチャンネルの値がこの後すぐ設定し直される
	m_bMmtStreamAvailable.store(false, std::memory_order_release);
#endif

	// 調査用: どの処理で時間がかかっているか切り分けるための計測
	const ULONGLONG dwCloseStart = ::GetTickCount64();

	// スレッド終了要求セット
	m_bLoopIoThread = FALSE;
	if (m_hStartIoEvent) ::SetEvent(m_hStartIoEvent);

	// サーバーへの切断通知を最優先で行う
	// (スレッド終了やハンドル開放より前にshutdown()でFINを即座に送出することで、
	//  万一スレッド終了処理が詰まった場合でも、サーバー側には速やかに切断が伝わるようにする。
	//  また、未読の受信データが残った状態でいきなりclosesocket()するとRSTが送出され
	//  サーバー側が切断を検知できないことがあるため、先に正常なshutdown()を行う)
	if (m_sock != INVALID_SOCKET) {
		::shutdown(m_sock, SD_BOTH);

		// 保留中の非同期WSARecvを強制キャンセルし、Push/PopIoThreadが速やかに
		// ループを抜けられるようにする。ワーカースレッドは正常終了まで待つ。
		::CancelIoEx((HANDLE)m_sock, NULL);
	}

	// Never terminate a running worker: it may own a critical section or CAS state.
	for (HANDLE *thread : {&m_hPushIoThread, &m_hPopIoThread
#ifdef ENABLE_MMT4K
		, &m_hMmtConvertThread
#endif
	}) {
		if (*thread) {
			::WaitForSingleObject(*thread, INFINITE);
			::CloseHandle(*thread);
			*thread = NULL;
		}
	}
	if (m_hStartIoEvent) {
		::CloseHandle(m_hStartIoEvent);
		m_hStartIoEvent = NULL;
	}

	// イベント開放(両スレッドの終了を待った後なので、SetEvent()との競合は起きない)
	if (m_hOnStreamEvent) {
		::CloseHandle(m_hOnStreamEvent);
		m_hOnStreamEvent = NULL;
	}

	// ソケットクローズ
	// (バッファ(AsyncIoReq)の解放より必ず前に行う。未完了のWSARecvが残ったまま
	//  バッファを解放すると、カーネルが解放済みヒープ上のWSAOVERLAPPED/RxdBuffへ
	//  完了状態や受信データを書き戻し、プロセスヒープを破壊する。破壊の顕在化は
	//  後続の大きなメモリ確保時(例: 別BonDriverのロード時)まで遅れるため、
	//  原因の分かりにくいクラッシュになる)
	if (m_sock != INVALID_SOCKET) {
		if (closesocket(m_sock) == SOCKET_ERROR) {
			TCHAR szDebugOut[128];
			::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::CloseTuner() closesocket error %d\n"), TEXT(TUNER_NAME), WSAGetLastError());
			::OutputDebugString(szDebugOut);
		}
		m_sock = INVALID_SOCKET;
	}

	// 未完了リクエストの完了待ちとイベント開放
	// (closesocket()により保留中のI/Oはキャンセルされるが、完了通知はごく短い間
	//  非同期に遅れる。HasOverlappedIoCompleted()がTRUEになるまで待ってから解放する。
	//  IORS_BUSY以外のスロットのhEventはPopIoRequest()で既に閉じている。)
	if (m_pIoReqBuff) {
		for (DWORD dwIndex = 0; dwIndex < ASYNCBUFFSIZE; dwIndex++) {
			AsyncIoReq *pReq = &m_pIoReqBuff[dwIndex];

			if (pReq->dwState != IORS_BUSY || !pReq->OverLapped.hEvent) {
				continue;
			}

			// Cancellation completion owns the OVERLAPPED and receive buffer until
			// Internal leaves STATUS_PENDING. A timeout is not permission to free it.
			while (!HasOverlappedIoCompleted(&pReq->OverLapped)) {
				if (::WaitForSingleObject(pReq->OverLapped.hEvent, 1000) == WAIT_FAILED)
					::Sleep(1);
			}

			::CloseHandle(pReq->OverLapped.hEvent);
			pReq->OverLapped.hEvent = NULL;
			pReq->dwState = IORS_IDLE;
		}
	}

	// バッファ開放
	FreeIoReqBuff(m_pIoReqBuff);
	m_pIoReqBuff = NULL;
	m_pIoPushReq = NULL;
	m_pIoPopReq = NULL;
	m_pIoGetReq = NULL;

	m_dwBusyReqNum = 0UL;
	m_dwReadyReqNum = 0UL;

	// チャンネル初期化
	m_dwCurSpace = 0UL;
	m_dwCurChannel = 0xFFFFFFFFUL;

	// ミューテックス開放
	if (m_hMutex) {
		::ReleaseMutex(m_hMutex);
		::CloseHandle(m_hMutex);
		m_hMutex = NULL;
	}

	m_fBitRate = 0.0f;
	m_u64RecvBytes.store(0, std::memory_order_relaxed);

	{
		TCHAR szDebugOut[128];
		::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::CloseTuner() total elapsed = %llu ms\n"), TEXT(TUNER_NAME), ::GetTickCount64() - dwCloseStart);
		::OutputDebugString(szDebugOut);
	}
}

const DWORD CBonTuner::WaitTsStream(const DWORD dwTimeOut)
{
	// 終了チェック
	if (!m_hOnStreamEvent || !m_bLoopIoThread) {
		return WAIT_ABANDONED;
	}

	// イベントがシグナル状態になるのを待つ
	const DWORD dwRet = ::WaitForSingleObject(m_hOnStreamEvent, (dwTimeOut)? dwTimeOut : INFINITE);

	switch (dwRet) {
		case WAIT_ABANDONED :
			// チューナが閉じられた
			return WAIT_ABANDONED;

		case WAIT_OBJECT_0 :
		case WAIT_TIMEOUT :
			// ストリーム取得可能 or チューナが閉じられた
			return (m_bLoopIoThread)? dwRet : WAIT_ABANDONED;

		case WAIT_FAILED :
		default:
			// 例外
			return WAIT_FAILED;
	}
}

const DWORD CBonTuner::GetReadyCount()
{
#ifdef ENABLE_MMT4K
	if (m_bMmtMode) {
		CAutoLock lock(m_MmtLock);
		return m_MmtOutputQueue.empty() ? 0UL : 1UL;
	}
#endif
	// 取り出し可能TSデータ数を取得する
	CAutoLock lock(m_CriticalSection);
	return m_dwReadyReqNum;
}

const BOOL CBonTuner::GetTsStream(BYTE *pDst, DWORD *pdwSize, DWORD *pdwRemain)
{
	BYTE *pSrc = NULL;

	// TSデータをバッファから取り出す
	if (GetTsStream(&pSrc, pdwSize, pdwRemain)) {
		if (*pdwSize) {
			::CopyMemory(pDst, pSrc, *pdwSize);
		}

		return TRUE;
	}

	return FALSE;
}

const BOOL CBonTuner::GetTsStream(BYTE **ppDst, DWORD *pdwSize, DWORD *pdwRemain)
{
	if (!ppDst || !pdwSize || !pdwRemain) {
		return FALSE;
	}

#ifdef ENABLE_MMT4K
	// MMT/TLV(4K/8K)チャンネルの場合、変換済みTSはMmtConvertThreadが
	// m_MmtOutputQueueに貯めている。ここでは払い出すだけで、重い
	// MMT/TLV→TS変換処理自体は行わない(呼び出し元=TVTestの読み出し
	// スレッドを変換処理でブロックしないため。動きの多いシーン等で
	// ビットレートが跳ね上がった際のカクつき対策)。
	if (m_bMmtMode) {
		::EnterCriticalSection(&m_MmtLock);
		m_MmtOutputBuffer.swap(m_MmtOutputQueue);
		m_MmtOutputQueue.clear();
		const bool bMoreQueued = !m_MmtOutputQueue.empty();
		::LeaveCriticalSection(&m_MmtLock);

		*ppDst = m_MmtOutputBuffer.data();
		*pdwSize = static_cast<DWORD>(m_MmtOutputBuffer.size());
		*pdwRemain = bMoreQueued ? 1UL : 0UL;

		return TRUE;
	}
#endif

	// TSデータをバッファから取り出す(PurgeTsStream()との競合によるアンダーフロー防止のためロック内で判定する)
	CAutoLock lock(m_CriticalSection);
	if (!m_pIoGetReq) {
		return FALSE;
	}

	if (m_dwReadyReqNum) {
		if (m_pIoGetReq->dwState == IORS_RECV) {
			// データ取得
			*ppDst = m_pIoGetReq->RxdBuff;
			*pdwSize = m_pIoGetReq->dwRxdSize;

			// バッファ位置を進める
			m_pIoGetReq = m_pIoGetReq->pNext;
			m_dwReadyReqNum--;
			*pdwRemain = m_dwReadyReqNum;

			return TRUE;
		}

		// 例外
		return FALSE;
	}

	// 取り出し可能なデータがない
	*pdwSize = 0;
	*pdwRemain = 0;

	return TRUE;
}

void CBonTuner::PurgeTsStream()
{
	// バッファから取り出し可能データをパージする
	::EnterCriticalSection(&m_CriticalSection);
	m_pIoGetReq = m_pIoPopReq;
	m_dwReadyReqNum = 0;
#ifdef ENABLE_MMT4K
	++m_MmtGeneration;
#endif
	::LeaveCriticalSection(&m_CriticalSection);

#ifdef ENABLE_MMT4K
	// MmtConvertThreadが動作中の可能性があるため、m_pMmt4kConverterへの
	// アクセスはm_MmtLockで排他する
	::EnterCriticalSection(&m_MmtLock);
	if (m_bMmtMode && m_pMmt4kConverter) {
		m_pMmt4kConverter->Reset();
	}
	m_MmtOutputQueue.clear();
	m_MmtOutputBuffer.clear();
	::LeaveCriticalSection(&m_MmtLock);
#endif
}

void CBonTuner::Release()
{
	// インスタンス開放
	delete this;
}

LPCWSTR CBonTuner::GetTunerName(void)
{
	// チューナ名を返す
	return TUNER_NAME_W;
}

const BOOL CBonTuner::IsTunerOpening(void)
{
	// チューナの使用中の有無を返す(全プロセスを通して)
	HANDLE hMutex = ::OpenMutex(MUTEX_ALL_ACCESS, FALSE, MUTEX_NAME);

	if (hMutex) {
		// 既にチューナは開かれている
		::CloseHandle(hMutex);
		return TRUE;
	}

	// チューナは開かれていない
	return FALSE;
}

// 使用可能なチューニング空間を返す
LPCWSTR CBonTuner::EnumTuningSpace(const DWORD dwSpace)
{
	static std::wstring wSpaceName;
	
	if (dwSpace >= g_SpaceTypes.size()) {
		return NULL;
	}

	wSpaceName = utf8_to_wstring(g_SpaceTypes[dwSpace].name);

	return wSpaceName.c_str();
}

LPCWSTR CBonTuner::EnumChannelName(const DWORD dwSpace, const DWORD dwChannel)
{
	if (dwSpace < g_SpaceTypes.size() && dwChannel < g_SpaceTypes[dwSpace].channel_indices.size())
	{
		static std::wstring wChannelName;
		const auto index = g_SpaceTypes[dwSpace].channel_indices[dwChannel];

		if (g_Channel_JSON.is_array() && index < g_Channel_JSON.size() && g_Channel_JSON[index].is_object())
		{
			const auto& ch_json = g_Channel_JSON[index];
			const auto name_it = ch_json.find("name");

			if (name_it != ch_json.end() && name_it->is_string())
			{
				const std::string s = name_it->get<std::string>();
				wChannelName = utf8_to_wstring(std::u8string(reinterpret_cast<const char8_t *>(s.data()), s.size()));

				return wChannelName.c_str();
			}
		}
	}
	return NULL;
}

const DWORD CBonTuner::GetCurSpace(void)
{
	// 現在のチューニング空間を返す
	return m_dwCurSpace;
}

const DWORD CBonTuner::GetCurChannel(void)
{
	// 現在のチャンネルを返す
	return m_dwCurChannel;
}

CBonTuner::AsyncIoReq * CBonTuner::AllocIoReqBuff(const DWORD dwBuffNum)
{
	if (dwBuffNum < 2) {
		return NULL;
	}

	// メモリを確保する
	AsyncIoReq *pNewBuff = new (std::nothrow) AsyncIoReq [dwBuffNum];
	if (!pNewBuff) {
		return NULL;
	}

	// ゼロクリア
	::ZeroMemory(pNewBuff, sizeof(AsyncIoReq) * dwBuffNum);

	// リンクを構築する
	DWORD dwIndex;
	for(dwIndex = 0 ; dwIndex < ( dwBuffNum - 1 ) ; dwIndex++) {
		pNewBuff[dwIndex].pNext= &pNewBuff[dwIndex + 1];
	}

	pNewBuff[dwIndex].pNext = &pNewBuff[0];

	return pNewBuff;
}

void CBonTuner::FreeIoReqBuff(CBonTuner::AsyncIoReq *pBuff)
{
	if (!pBuff) {
		return;
	}

	// バッファを開放する
	delete [] pBuff;
}

DWORD WINAPI CBonTuner::PushIoThread(LPVOID pParam)
{
	CBonTuner *pThis = (CBonTuner *)pParam;

#ifdef _DEBUG
	::OutputDebugString(TEXT("CBonTuner::PushIoThread() Start!\n"));
#endif
	// ドライバにTSデータリクエストを発行する
	::WaitForSingleObject(pThis->m_hStartIoEvent, INFINITE);

	while (pThis->m_bLoopIoThread) {

		// リクエスト処理待ちが規定未満、かつリング全体(処理待ち+ストア待ち)が
		// まだ満杯でない場合のみ追加する。
		// (busy+readyがASYNCBUFFSIZEに達している状態で追加すると、m_pIoPushReqが
		//  指す先はGetTsStream()でまだ読まれていない(IORS_RECVの)スロットであり、
		//  そこへ新規WSARecvを発行すると未読データを上書き破壊してしまう。
		//  消費側が追いつかない場合はここで待たせ、TCPの受信バッファ側に
		//  自然にバックプレッシャーをかける)
		DWORD dwBusy = 0, dwReady = 0;
		{
			CAutoLock lock(pThis->m_CriticalSection);
			dwBusy = pThis->m_dwBusyReqNum;
			dwReady = pThis->m_dwReadyReqNum;
		}
		if (dwBusy < REQRESERVNUM && (dwBusy + dwReady) < ASYNCBUFFSIZE) {

			// ドライバにTSデータリクエストを発行する(HTTPなので受信要求のみ)
			if (!pThis->PushIoRequest(pThis->m_sock)) {
				// エラー発生
				break;
			}

		} else {
			// リクエスト処理待ちがフル、またはリングが満杯の場合はウェイト
			::Sleep(REQPOLLINGWAIT);
		}
	}
#ifdef _DEBUG
	::OutputDebugString(TEXT("CBonTuner::PushIoThread() End!\n"));
#endif
	return 0;
}

DWORD WINAPI CBonTuner::PopIoThread(LPVOID pParam)
{
	CBonTuner *pThis = (CBonTuner *)pParam;

	// 処理済リクエストをポーリングしてリクエストを完了させる
	::WaitForSingleObject(pThis->m_hStartIoEvent, INFINITE);

	while (pThis->m_bLoopIoThread) {

		// 処理済データがあればリクエストを完了する
		DWORD dwBusy = 0;
		{
			CAutoLock lock(pThis->m_CriticalSection);
			dwBusy = pThis->m_dwBusyReqNum;
		}
		if (dwBusy) {

			// リクエストを完了する
			if (!pThis->PopIoRequest(pThis->m_sock)) {
				// エラー発生
				break;
			}
		} else {
			// 処理待ちリクエストがない間はビジーループにせず、CPUコアの
			// 占有を避ける(応答性を保つため短い間隔にする)
			::Sleep(1);
		}
	}

	return 0;
}

#ifdef ENABLE_MMT4K
// MMT/TLV(4K/8K)チャンネルを選局中かどうか。
// Write_MMTSは録画中(AddTSBuff()の中)からもこれを問い合わせるため、
// m_ChannelLockは取らない。SetChannel()は再接続待ちで数秒かかることがあり、
// そこでブロックすると録画側の書き込みスレッドを止めてしまうため。
bool CBonTuner::IsMmtStreamActive() const
{
	return m_bMmtStreamAvailable.load(std::memory_order_acquire);
}

// MMT/TLV(4K/8K)チャンネル専用: 生の受信データを消費してMMT/TLV→TS変換を行い、
// 結果をm_MmtOutputQueueに貯める。この重い変換処理(MMT/TLVデマルチプレクス・
// ACAS復号・TS再多重化)をGetTsStream()の呼び出し元(TVTestの読み出しスレッド)
// から切り離すことで、動きの多いシーン等でビットレートが跳ね上がった際に
// TVTest側の読み出しがブロックされてカクつくのを防ぐ。
DWORD WINAPI CBonTuner::MmtConvertThread(LPVOID pParam)
{
	CBonTuner *pThis = (CBonTuner *)pParam;

	::WaitForSingleObject(pThis->m_hStartIoEvent, INFINITE);

	// 変換済みキューが上限に達している間は生データの取り出しを止め、
	// 受信リング→TCP受信バッファへとバックプレッシャーをかける。
	// 上限判定は変換後に既に取っているm_MmtLockの区間内で行い、ループ毎に
	// 余分にロックを取らない(上限超過中だけ、待機後に取り直して再判定する)
	bool bQueueFull = false;

	while (pThis->m_bLoopIoThread) {

		if (bQueueFull) {
			::Sleep(REQPOLLINGWAIT);
			CAutoLock lock(pThis->m_MmtLock);
			bQueueFull = (pThis->m_MmtOutputQueue.size() >= MAX_MMT_OUTPUT_QUEUE_BYTES);
			continue;
		}

		// 生データを1コマ取り出す(GetTsStream()と同じリング操作)。
		// スロットの内容はロック区間内でローカルバッファへコピーしてから使う。
		// (ロック解放後だと、そのスロットはPushIoThreadに再利用され得るため、
		//  ポインタを外へ持ち出したまま参照するとデータ競合になる)
		BYTE localBuf[TSDATASIZE];
		DWORD dwRawSize = 0;
		bool bGot = false;
		uint64_t generation = 0;

		::EnterCriticalSection(&pThis->m_CriticalSection);
		if (pThis->m_dwReadyReqNum && pThis->m_pIoGetReq && pThis->m_pIoGetReq->dwState == IORS_RECV) {
			generation = pThis->m_MmtGeneration.load();
			dwRawSize = pThis->m_pIoGetReq->dwRxdSize;
			if (dwRawSize) {
				::CopyMemory(localBuf, pThis->m_pIoGetReq->RxdBuff, dwRawSize);
			}
			pThis->m_pIoGetReq = pThis->m_pIoGetReq->pNext;
			pThis->m_dwReadyReqNum--;
			bGot = true;
		}
		::LeaveCriticalSection(&pThis->m_CriticalSection);

		if (!bGot) {
			::Sleep(1);
			continue;
		}

		// MMT/TLV→TS変換(重い処理はここに隔離する)
		bool bHasOutput = false;
		::EnterCriticalSection(&pThis->m_MmtLock);
		if (pThis->m_bLoopIoThread && generation == pThis->m_MmtGeneration.load() && pThis->m_pMmt4kConverter) {
			pThis->m_pMmt4kConverter->Push(localBuf, dwRawSize);
			std::vector<uint8_t> out = pThis->m_pMmt4kConverter->TakeOutput();
			if (!out.empty()) {
				pThis->m_MmtOutputQueue.insert(pThis->m_MmtOutputQueue.end(), out.begin(), out.end());
				bHasOutput = true;
			}
		}
		bQueueFull = (pThis->m_MmtOutputQueue.size() >= MAX_MMT_OUTPUT_QUEUE_BYTES);
		::LeaveCriticalSection(&pThis->m_MmtLock);
		if (bHasOutput && pThis->m_hOnStreamEvent) {
			::SetEvent(pThis->m_hOnStreamEvent);
		}
	}

	return 0;
}
#endif

const BOOL CBonTuner::PushIoRequest(SOCKET sock)
{
	// ドライバに非同期リクエストを発行する

	// オープンチェック
	if (sock == INVALID_SOCKET)return FALSE;

	// リクエストセット
	m_pIoPushReq->dwRxdSize = 0;

	// イベント設定
	::ZeroMemory(&m_pIoPushReq->OverLapped, sizeof(WSAOVERLAPPED));
	if (!(m_pIoPushReq->OverLapped.hEvent = ::CreateEvent(NULL, TRUE, FALSE, NULL)))return FALSE;

	// HTTP受信を要求スルニダ！
	DWORD Flags = 0;
	WSABUF wsaBuf{};
	wsaBuf.buf = (char *)m_pIoPushReq->RxdBuff;
	wsaBuf.len = sizeof(m_pIoPushReq->RxdBuff);
	if (SOCKET_ERROR == WSARecv(sock, &wsaBuf, 1, &m_pIoPushReq->dwRxdSize, &Flags, &m_pIoPushReq->OverLapped, NULL)) {
		int sock_err = WSAGetLastError();
		if (sock_err != ERROR_IO_PENDING) {
			::CloseHandle(m_pIoPushReq->OverLapped.hEvent);
			m_pIoPushReq->OverLapped.hEvent = NULL;
			return FALSE;
		}
	}

	m_pIoPushReq->dwState = IORS_BUSY;

	// バッファ状態更新
	::EnterCriticalSection(&m_CriticalSection);
	m_pIoPushReq = m_pIoPushReq->pNext;
	m_dwBusyReqNum++;
	::LeaveCriticalSection(&m_CriticalSection);

	return TRUE;
}

const BOOL CBonTuner::PopIoRequest(SOCKET sock)
{
	// 非同期リクエストを完了する

	// オープンチェック
	if (sock == INVALID_SOCKET) {
		return FALSE;
	}

	// 状態チェック
	if (m_pIoPopReq->dwState != IORS_BUSY) {
		// 例外
		return TRUE;
	}

	// リクエスト取得
	DWORD Flags=0;
	const BOOL bRet = ::WSAGetOverlappedResult(sock, &m_pIoPopReq->OverLapped, &m_pIoPopReq->dwRxdSize, FALSE, &Flags);

	// エラーチェック
	if (!bRet) {
		int sock_err = WSAGetLastError();
		if (sock_err == ERROR_IO_INCOMPLETE) {
			// 処理未完了
			::Sleep(REQPOLLINGWAIT);
			return TRUE;
		}
	}

	// 総受信サイズ加算
	// (ビットレート計算はGetSignalLevel()の呼び出し元スレッドだけで行う。
	//  ここでも計算するとm_u64LastCalcTick等を2スレッドから同時に書き換えてしまう)
	m_u64RecvBytes.fetch_add(m_pIoPopReq->dwRxdSize, std::memory_order_relaxed);

	// イベント削除
	::CloseHandle(m_pIoPopReq->OverLapped.hEvent);
	m_pIoPopReq->OverLapped.hEvent = NULL;

	if (!bRet || m_pIoPopReq->dwRxdSize == 0) {
		// The completed error or clean EOF no longer owns an event or pending I/O.
		m_pIoPopReq->dwState = IORS_IDLE;
		return FALSE;
	}

	m_pIoPopReq->dwState = IORS_RECV;

	// バッファ状態更新
	::EnterCriticalSection(&m_CriticalSection);
	m_pIoPopReq = m_pIoPopReq->pNext;
	m_dwBusyReqNum--;
	m_dwReadyReqNum++;
	::LeaveCriticalSection(&m_CriticalSection);

	// イベントセット
	::SetEvent(m_hOnStreamEvent);

	return TRUE;
}


// チャンネル設定
const BOOL CBonTuner::SetChannel(const BYTE bCh)
{
	if (bCh < 13) return FALSE;
	return SetChannel((DWORD)0, (DWORD)(bCh - 13));
}


// チャンネル設定
const BOOL CBonTuner::SetChannel(const DWORD dwSpace, const DWORD dwChannel)
{
	// SetChannel()の多重呼び出しを排他する(内部で呼ぶCloseTuner()は同一
	// スレッドからの再入になるためブロックしない)
	CAutoLock lock(m_ChannelLock);

	bool bIsMmt = false;
	std::string url = make_channel_url(dwSpace, dwChannel, g_DecodeB25, g_Channel_JSON, &bIsMmt);

	if (url.empty()) return FALSE;

	// 調査用: どの処理で時間がかかっているか切り分けるための計測
	const ULONGLONG dwSetChannelStart = ::GetTickCount64();

	// 一旦クローズ
	CloseStream();

	{
		TCHAR szDebugOut[128];
		::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::SetChannel() CloseTuner elapsed = %llu ms\n"), TEXT(TUNER_NAME), ::GetTickCount64() - dwSetChannelStart);
		::OutputDebugString(szDebugOut);
	}

#ifdef ENABLE_MMT4K
	m_bMmtMode = bIsMmt;
	if (m_bMmtMode) {
		if (!m_pMmt4kConverter) {
			m_pMmt4kConverter = std::make_unique<Mmt4kConverter>();
			m_bMmtConverterInit = false;
		}
		if (!m_bMmtConverterInit) {
			if (!m_pMmt4kConverter->Init(g_Mmt4kSmartCardReaderName, g_Mmt4kCasProxyServer, g_Mmt4kCustomWinscardDLL, g_Mmt4kConvertResolutionGaiji != 0, g_Mmt4kUseSmartCard != 0)) {
				m_pMmt4kConverter.reset();
				return FALSE;
			}
			m_bMmtConverterInit = true;
		}
		m_pMmt4kConverter->Reset();
	}
	m_MmtOutputQueue.clear();
	m_MmtOutputBuffer.clear();

	// MMT/TLVコンバータの用意ができたのでMMTS保存の受け入れを再開する。
	// この後の接続やスレッド起動で失敗した場合はcatch節のCloseTuner()で
	// falseに戻る(コンバータのInit失敗による上のreturn FALSEでは、
	// 冒頭のCloseTuner()でfalseになったまま)
	m_bMmtStreamAvailable.store(m_bMmtMode, std::memory_order_release);
#endif

	try{
		// バッファ確保
		if (!(m_pIoReqBuff = AllocIoReqBuff(ASYNCBUFFSIZE))) {
			throw 7UL;
		}

		// バッファ位置同期
		m_pIoPushReq = m_pIoReqBuff;
		m_pIoPopReq = m_pIoReqBuff;
		m_pIoGetReq = m_pIoReqBuff;
		m_dwBusyReqNum = 0;
		m_dwReadyReqNum = 0;

		std::string serverRequest = "GET " + url +" HTTP/1.0\r\nX-Mirakurun-Priority: " + std::to_string(g_Priority) + "\r\n\r\n";

		// 接続を張り直すリトライはせず、1回の接続でサーバーの応答を待ち続ける
		// (理由は上のHTTP_STATUS_TIMEOUT_MSのコメントを参照)
		int httpStatus = 0;
		{
			const ULONGLONG dwAttemptStart = ::GetTickCount64();
			struct addrinfo hints;
			struct addrinfo* res = NULL;
			struct addrinfo* ai;

			memset(&hints, 0, sizeof(hints));
			hints.ai_family = AF_UNSPEC;
			hints.ai_socktype = SOCK_STREAM;
			hints.ai_protocol = IPPROTO_TCP;
			hints.ai_flags = AI_NUMERICSERV;
			if (getaddrinfo(g_ServerHost, g_ServerPort, &hints, &res) != 0) {
				throw 1UL;
			}

			for (ai = res; ai; ai = ai->ai_next) {
				m_sock = ConnectWithTimeout(ai, 10000);
				if (m_sock != INVALID_SOCKET) break;
			}
			freeaddrinfo(res);

			if (m_sock == INVALID_SOCKET) {
				TCHAR szDebugOut[128];
				::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::SetChannel() connection error %d\n"), TEXT(TUNER_NAME), WSAGetLastError());
				::OutputDebugString(szDebugOut);
				throw 1UL;
			}

			const ULONGLONG dwConnectDone = ::GetTickCount64();

			if (!SendAll(m_sock, serverRequest.data(), serverRequest.size())) {
				TCHAR szDebugOut[128];
				::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::SetChannel() send error %d\n"), TEXT(TUNER_NAME), WSAGetLastError());
				::OutputDebugString(szDebugOut);
				throw 1UL;
			}

			const ULONGLONG dwSendDone = ::GetTickCount64();

			// レスポンスのステータスコードを確認する
			const bool bStatusOk = RecvHttpStatusCode(m_sock, httpStatus, HTTP_STATUS_TIMEOUT_MS) && httpStatus == 200;
			const ULONGLONG dwRecvDone = ::GetTickCount64();

			{
				TCHAR szDebugOut[256];
				::StringCbPrintf(szDebugOut, _countof(szDebugOut),
					TEXT("%s: CBonTuner::SetChannel() status=%d connect=%llums send=%llums recv=%llums since_start=%llums\n"),
					TEXT(TUNER_NAME), httpStatus,
					dwConnectDone - dwAttemptStart, dwSendDone - dwConnectDone, dwRecvDone - dwSendDone,
					dwRecvDone - dwSetChannelStart);
				::OutputDebugString(szDebugOut);
			}

			if (!bStatusOk) {
				closesocket(m_sock);
				m_sock = INVALID_SOCKET;
				throw 6UL;
			}
		}

		// イベント作成
		if (!(m_hOnStreamEvent = ::CreateEvent(NULL, FALSE, FALSE, NULL))) {
			throw 2UL;
		}

		m_hStartIoEvent = ::CreateEvent(NULL, TRUE, FALSE, NULL);
		if (!m_hStartIoEvent) throw 3UL;
		// スレッド起動
		m_hPushIoThread = StartWorker(CBonTuner::PushIoThread, this);
		m_hPopIoThread = StartWorker(CBonTuner::PopIoThread, this);
#ifdef ENABLE_MMT4K
		// MMT/TLV(4K/8K)チャンネルの場合のみ、変換専用スレッドを起動する
		if (m_bMmtMode) {
			m_hMmtConvertThread = StartWorker(CBonTuner::MmtConvertThread, this);
		}
#endif

		if (!m_hPushIoThread || !m_hPopIoThread
#ifdef ENABLE_MMT4K
			|| (m_bMmtMode && !m_hMmtConvertThread)
#endif
			) {
			throw 3UL;
		}
		// 受信開始前にパージし、初回レスポンスの本体を捨てない。
		PurgeTsStream();
		m_bLoopIoThread = TRUE;
		if (!::SetEvent(m_hStartIoEvent)) throw 4UL;

		// ミューテックス作成
		if (!(m_hMutex = ::CreateMutex(NULL, TRUE, MUTEX_NAME))) {
			throw 5UL;
		}

	} catch (const DWORD dwErrorStep) {
		// エラー発生
		TCHAR szDebugOut[1024];
		::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::SetChannel() dwErrorStep = %lu (SetChannel elapsed = %llu ms)\n"), TEXT(TUNER_NAME), dwErrorStep, ::GetTickCount64() - dwSetChannelStart);
		::OutputDebugString(szDebugOut);

		CloseStream();
		return FALSE;
	}

	// チャンネル情報更新
	m_dwCurSpace = dwSpace;
	m_dwCurChannel = dwChannel;

	{
		TCHAR szDebugOut[128];
		::StringCbPrintf(szDebugOut, _countof(szDebugOut), TEXT("%s: CBonTuner::SetChannel() total elapsed = %llu ms\n"), TEXT(TUNER_NAME), ::GetTickCount64() - dwSetChannelStart);
		::OutputDebugString(szDebugOut);
	}

	return TRUE;
}

// 信号レベル(ビットレート)取得
const float CBonTuner::GetSignalLevel(void)
{
	CalcBitRate();
	return m_fBitRate;
}

void CBonTuner::CalcBitRate()
{
	ULONGLONG u64CurrentTick = ::GetTickCount64();
	ULONGLONG u64Span = DiffTime(m_u64LastCalcTick, u64CurrentTick);

	if (u64Span >= BITRATE_CALC_TIME) {
		const ULONGLONG u64RecvBytes = m_u64RecvBytes.exchange(0, std::memory_order_relaxed);
		m_fBitRate = (float)(((double)u64RecvBytes*(8*1000))/((double)u64Span*(1024*1024)));
		m_u64LastCalcTick = u64CurrentTick;
	}
	return;
}

void CBonTuner::GetApiChannels(json& json_array, int service_split)
{
	// この関数はCBonTunerのコンストラクタから呼ばれる。Mirakurunが落ちている等で
	// 応答が得られなくても例外をDLLの外(TVTest)へ投げてはいけないので、失敗した
	// 場合はチャンネル無しの空配列として扱う
	json_array = json::array();

	const std::string path = (service_split == 1) ? "/api/services" : "/api/channels";

	int status = 0;
	std::string body;
	if (!HttpGet(path, status, body) || status != 200) {
		char szDebugOut[256];
		::StringCbPrintfA(szDebugOut, _countof(szDebugOut), "%s: CBonTuner::GetApiChannels() failed. status = %d, path = %s\n", TUNER_NAME, status, path.c_str());
		::OutputDebugStringA(szDebugOut);
		return;
	}

	try {
		json parsed = json::parse(body);
		if (!parsed.is_array()) {
			throw std::runtime_error("response is not an array");
		}
		json_array = std::move(parsed);
	} catch (const std::exception &e) {
		char szDebugOut[256];
		::StringCbPrintfA(szDebugOut, _countof(szDebugOut), "%s: CBonTuner::GetApiChannels() parse failed. %s\n", TUNER_NAME, e.what());
		::OutputDebugStringA(szDebugOut);
	}
}

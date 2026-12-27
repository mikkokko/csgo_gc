#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#include <sstream>
#pragma comment(lib,"winhttp.lib")
#undef SendMessage
#undef GetMessage
#undef CreateEvent
#undef ERROR
namespace {
struct SdvigHandle {
    HINTERNET h;
    ~SdvigHandle(){ if(h) WinHttpCloseHandle(h); }
};
std::string SdvigRequest(std::string body) {
    SdvigHandle session{WinHttpOpen(L"Sdvig",WINHTTP_ACCESS_TYPE_NO_PROXY,nullptr,nullptr,0)};
    if(!session.h) return {};
    WinHttpSetTimeouts(session.h,500,500,500,3000);
    SdvigHandle conn{WinHttpConnect(session.h,L"127.0.0.1",8783,0)};
    if(!conn.h) return {};
    SdvigHandle req{WinHttpOpenRequest(conn.h,L"POST",L"/match",nullptr,nullptr,nullptr,0)};
    if(!req.h) return {};
    DWORD policy=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req.h,WINHTTP_OPTION_REDIRECT_POLICY,&policy,sizeof(policy));
    DWORD size=static_cast<DWORD>(body.size());
    if(!WinHttpSendRequest(req.h,L"Content-Type: application/octet-stream",-1L,body.data(),size,size,0)
        || !WinHttpReceiveResponse(req.h,nullptr))return {};
    char buf[256]; DWORD n=0;
    std::string result;
    while(WinHttpReadData(req.h,buf,sizeof(buf),&n)&&n){
        result.append(buf,n);
        if(result.size()>512)return {};
    }
    return result;
}
}
void ClientGC::SdvigSearch(GCMessageRead *start) {
    std::string cmd;
    if(start){
        CMsgGCCStrike15_v2_MatchmakingStart msg;
        if(!start->ReadProtobuf(msg))return;
        if(!m_searchKey.empty())SdvigRequest("stop "+m_searchKey);
        m_searchKey.clear();
        m_lastPhase.clear();
        m_searchMode=msg.game_type();
        m_searchLobby = msg.lobby_id();
        m_searchParty = {AccountId()};
        bool valid = !m_searchLobby || ReadParty(m_searchLobby, m_searchParty);
        for (auto id : msg.account_ids())
            if (id != AccountId() && (m_searchParty.size() != 2 || id != m_searchParty[1]))
                valid = false;
        if (valid)
        {
            cmd = std::format("start {} {} {}", AccountId(), m_searchMode, m_searchLobby);
            if (m_searchParty.size() == 2)
                cmd += " " + std::to_string(m_searchParty[1]);
            Platform::Print("[SD23] Search mode {} party {}\n", m_searchMode, m_searchParty.size());
        }
        else
            Platform::Print("[SD23] Lobby owner or roster mismatch\n");
    }
    else
    {
        std::vector<uint32_t> current;
        if (m_searchLobby && (!ReadParty(m_searchLobby, current) || current != m_searchParty))
            cmd = "stop " + m_searchKey;
        else
            cmd = "poll " + m_searchKey;
    }
    std::istringstream reply(cmd.empty() ? std::string{} : SdvigRequest(cmd));
    std::string phase,key;
    uint64_t match=0;
    if(!(reply>>phase>>key>>match) || (phase!="queue" && phase!="offer"))phase="idle";
    m_searchKey=phase=="idle"?"":key;
    m_nextPoll=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    if(phase==m_lastPhase)return;
    m_lastPhase=phase;
    Platform::Print("[SD23] State {}\n",phase);
    CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
    if (phase == "offer" && match) {
        std::string srvIp = "127.0.0.1";
        uint32_t srvPort = 27016;
        uint32_t ipInt = 0x7f000001u;
        reply >> srvIp >> srvPort;
        {
            unsigned a = 0, b = 0, c = 0, d = 0;
            char dot1 = 0, dot2 = 0, dot3 = 0;
            std::istringstream ipStream(srvIp);
            if ((ipStream >> a >> dot1 >> b >> dot2 >> c >> dot3 >> d)
                && dot1 == '.' && dot2 == '.' && dot3 == '.'
                && a < 256 && b < 256 && c < 256 && d < 256)
                ipInt = (a << 24) | (b << 16) | (c << 8) | d;
        }
        m_lastOfferIp = srvIp;
        m_lastOfferPort = srvPort;
        m_lastOfferMatch = match;
        m_lastOfferAccounts.clear();
        uint32_t id;
        while (reply >> id) m_lastOfferAccounts.push_back(id);
        if (m_lastOfferAccounts.empty()) m_lastOfferAccounts.push_back(AccountId());

        // Matchmaking state 1 (waiting) then 4 (match ready / native ACCEPT popup)
        update.set_matchmaking(1);
        update.add_waiting_account_id_sessions(AccountId());
        SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);

        update.Clear();
        update.set_matchmaking(4);
        for (uint32_t acc : m_lastOfferAccounts) {
            update.add_waiting_account_id_sessions(acc);
            update.add_ongoingmatch_account_id_sessions(acc);
        }
        SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);

        CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve res;
        res.set_serverid(0x0140000000000001ull + (match & 0xffffull));
        res.set_reservationid(match);
        res.set_map("de_dust2");
        res.set_server_address(srvIp + ":" + std::to_string(srvPort));
        res.set_direct_udp_ip(ipInt);
        res.set_direct_udp_port(srvPort);
        auto *r = res.mutable_reservation();
        r->set_game_type(m_searchMode);
        r->set_match_id(match);
        r->set_server_version(13764);
        for (uint32_t acc : m_lastOfferAccounts) r->add_account_ids(acc);
        Platform::Print("[SD20] ACCEPT state=4 + Reserve sent {}:{} res={} ver=13764 accs={}\n",
            srvIp, srvPort, match, m_lastOfferAccounts.size());
        SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve, res);
    } else {
        update.set_matchmaking(phase == "idle" ? 0 : 1);
        SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);
    }
}

void ClientGC::SdvigOnServerPing(GCMessageRead *messageRead) {
    CMsgGCCStrike15_v2_MatchmakingClient2ServerPing ping;
    if (messageRead && messageRead->ReadProtobuf(ping)) {
        Platform::Print("[SD20] Client2ServerPing: gs={} dc={} final={}\n",
            ping.gameserverpings_size(), ping.data_center_pings_size(), ping.final_batch());
    }
    if (m_lastPhase == "offer" && m_lastOfferMatch && !m_lastOfferIp.empty()) {
        unsigned a = 0, b = 0, c = 0, d = 0;
        char dot1 = 0, dot2 = 0, dot3 = 0;
        uint32_t ipInt = 0x7f000001u;
        std::istringstream ipStream(m_lastOfferIp);
        if ((ipStream >> a >> dot1 >> b >> dot2 >> c >> dot3 >> d)
            && dot1 == '.' && dot2 == '.' && dot3 == '.'
            && a < 256 && b < 256 && c < 256 && d < 256)
            ipInt = (a << 24) | (b << 16) | (c << 8) | d;

        CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
        update.set_matchmaking(4);
        for (uint32_t acc : m_lastOfferAccounts) {
            update.add_waiting_account_id_sessions(acc);
            update.add_ongoingmatch_account_id_sessions(acc);
        }
        SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, update);

        CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve res;
        res.set_serverid(0x0140000000000001ull + (m_lastOfferMatch & 0xffffull));
        res.set_reservationid(m_lastOfferMatch);
        res.set_map("de_dust2");
        res.set_server_address(m_lastOfferIp + ":" + std::to_string(m_lastOfferPort));
        res.set_direct_udp_ip(ipInt);
        res.set_direct_udp_port(m_lastOfferPort);
        auto *r = res.mutable_reservation();
        r->set_game_type(m_searchMode);
        r->set_match_id(m_lastOfferMatch);
        r->set_server_version(13764);
        for (uint32_t acc : m_lastOfferAccounts) r->add_account_ids(acc);
        Platform::Print("[SD20] Re-sent state=4 + Reserve on ping -> {}:{}\n", m_lastOfferIp, m_lastOfferPort);
        SendMessageToGame(false, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve, res);
    }
}

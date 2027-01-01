#include "TcpConnection.h"

#include "DNS.h"
#include "../utils/Endianness.h"
#include "../utils/comparison.h"
#include "Network.h"
#include "../core/fb.h"
#include "../core/memory/memory.h"
#include "../core/PIT.h"
#include "../core/system.h"

#define CLOSE_TIMEOUT_US 1000000 // Maximum time spent closing connections upon shutdown

list<TcpConnection*> TcpConnection::connections = {};

void TcpConnection::add_ooo_segment(uint32_t seq, bool fin, uint32_t size, const void* payload)
{
    // Limit amount of stored data, and ensure it is limited to the receive window
    const uint32_t room = min(DEFAULT_TCP_WINDOW_SIZE - ooo_segments_total_size, tcb.RCV_NXT + tcb.RCV_WND - seq);
    if (size + fin > room) // FIN consumes a sequence number
        fin = false; // It comes after the part that is cut
    size = min(size, room);
    if (size == 0 && !fin)
        return;

    uint index = 0;
    for (const auto& ooo_segment : ooo_segments)
    {
        if (TCP::seq_before(ooo_segment.seq, seq))
        {
            index++;
            continue;
        }
        if (ooo_segment.seq == seq) // Duplicate
        {
            if (ooo_segment.size >= size)
                return;
            break;
        }
        break;
    }

    // Existing small segment, add new data
    if (ooo_seg* cur = ooo_segments.get(index); cur && cur->seq == seq)
    {
        ooo_segments_total_size -= cur->size;
        cur->payload = realloc(cur->payload, size);
        memcpy((char*)cur->payload + cur->size, (char*)payload + cur->size, size - cur->size);
        cur->size = size;
        cur->fin = fin;
        ooo_segments_total_size += cur->size;
        return;
    }

    // New segment
    void* payload_buf = malloc(size);
    memcpy(payload_buf, payload, size);
    const ooo_seg ooo_seg = {fin, seq, size, payload_buf};
    ooo_segments_total_size += size;

    ooo_segments.add(index, ooo_seg);
}

void TcpConnection::remove_ooo_segments(uint num_segments)
{
    for (uint i = 0; i < num_segments; ++i)
    {
        ooo_segments_total_size -= ooo_segments.begin()->size;
        free(ooo_segments.begin()->payload);
        ooo_segments.removeFirst();
    }
}

void TcpConnection::acknowledge(uint8_t* response_buf, bool fin)
{
    TCP::write_ack_header(response_buf, this, fin);
    if (fin)
        tcb.SND_NXT++; // FIN consumes a sequence number
}

uint8_t* TcpConnection::create_packet_response(uint16_t payload_size, const IPV4::packet_t* ipv4_packet,
                                               const Ethernet::packet_t* ethernet_packet,
                                               Ethernet::packet_info_t& response_info)
{
    return IPV4::create_packet(payload_size, IPV4_PROTOCOL_TCP, ipv4_packet->header.saddr,
                               (uint8_t*)ethernet_packet->header.src, response_info);
}

void TcpConnection::send_ack(const IPV4::packet_t* ipv4_packet, const Ethernet::packet_t* ethernet_packet, bool fin)
{
    Ethernet::packet_info_t response_info;
    acknowledge(create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet, response_info), fin);
    Network::send_packet(&response_info);
}

bool TcpConnection::is_acceptable(uint32_t seq, uint32_t len) const
{
    if (tcb.RCV_WND == 0)
        return len == 0 && seq == tcb.RCV_NXT;

    auto in_window = [this](uint32_t n) {
        return !TCP::seq_before(n, tcb.RCV_NXT) && TCP::seq_before(n, tcb.RCV_NXT + tcb.RCV_WND);
    };
    return in_window(seq) || (len > 0 && in_window(seq + len - 1));
}

void TcpConnection::close(const char* error_message)
{
    state = TCP::State::CLOSED;

    if (!listener)
    {
        if (error_message)
            printf_warn("%s\n", error_message);
        return;
    }

    listener->on_connection_terminated(error_message);
}

const uint8_t* TcpConnection::get_peer_ip() const
{
    return peer_ip;
}

uint16_t TcpConnection::get_peer_port() const
{
    return peer_port;
}

const char* TcpConnection::get_hostname() const
{
    return hostname;
}

void TcpConnection::on_hostname_resolved(const uint8_t peer_ip[4])
{
    memcpy(this->peer_ip, peer_ip, IPV4_ADDR_LEN);
    send_data(start_packet.data, start_packet.size);
}

TcpConnection::TcpConnection(uint8_t peer_ip[IPV4_ADDR_LEN], uint16_t peer_port) : hostname(nullptr), peer_port(peer_port)
{
    memcpy(ip, Network::ip, IPV4_ADDR_LEN);
    memcpy(this->peer_ip, peer_ip, IPV4_ADDR_LEN);

    while (port_used(port))
        port = Network::random_ephemeral_port();

    tcb.ISS = tcb.SND_UNA = tcb.SND_NXT = Network::generate_random_id32();

    connections.add(this);
}

TcpConnection::TcpConnection(const char* hostname, uint16_t peer_port) :
    TcpConnection(strcmp("host", hostname) ? Network::null_ip : Network::gateway_ip, peer_port)
{
    this->hostname = strdup(hostname);
}

void TcpConnection::set_listener(TCP_listener* listener)
{
    this->listener = listener;
}

TcpConnection::~TcpConnection()
{
    connections.remove(this);
    free((void*)hostname);
    delete[] (char*)start_packet.data; // Not sent, as the connection could not be established
    for (const auto& ooo_segment : ooo_segments)
        free(ooo_segment.payload);
}

void TcpConnection::initialize()
{
    state = TCP::State::SYN_SENT;
    TCP::send_sync(this);
    tcb.SND_NXT++; // SYN consumes one sequence number
}

void TcpConnection::handle_packet_syn_sent(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                           const Ethernet::packet_t* ethernet_packet)
{
    const auto packet = packet_info->packet;
    const auto flags = packet->flags;
    const uint32_t SEG_ACK = Endianness::switch32(packet->ack_num); // next sequence number expected by the peer
    const uint32_t SEG_SEQ = Endianness::switch32(packet->seq_num); // first sequence number of the segment

    if (flags & TCP_FLAG_SYN && flags & TCP_FLAG_ACK) // SYN response
    {
        if (SEG_ACK != tcb.SND_UNA + 1)
        {
            close("TCB: OOO packet received");
            return;
        }

        tcb.IRS = SEG_SEQ; // Set Initial Receive Sequence number
        tcb.RCV_NXT = SEG_SEQ + 1; // SYN consumes a sequence number
        tcb.SND_UNA++; // Previous packet have been acknowledged
        tcb.SND_WND = Endianness::switch16(packet->window_size);
        tcb.SND_WL1 = SEG_SEQ;
        tcb.SND_WL2 = SEG_ACK;

        send_ack(ipv4_packet, ethernet_packet);
        state = TCP::State::ESTABLISHED;

        // Now that connection is established, send the first packet
        send_data(start_packet.data, start_packet.size);
        start_packet = {}; // send_data freed it
        return;
    }
    if (flags == (TCP_FLAG_RST | TCP_FLAG_ACK))
    // Peer port is very likely to be closed
    {
        char error_msg[100]{};
        sprintf(error_msg, "TCP handshake with %d.%d.%d.%d on port %d failed", peer_ip[0], peer_ip[1],
                peer_ip[2], peer_ip[3], peer_port);

        close(error_msg);
        return;
    }

    handle_packet_unexpected(packet_info, ipv4_packet, ethernet_packet);
}

void TcpConnection::handle_packet_established(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                              const Ethernet::packet_t* ethernet_packet)
{
    const auto packet = packet_info->packet;
    const auto flags = packet->flags;
    const uint32_t SEG_ACK = Endianness::switch32(packet->ack_num); // next sequence number expected by the peer
    const uint32_t SEG_SEQ = Endianness::switch32(packet->seq_num); // first sequence number of the segment
    const uint32_t SEG_WND = Endianness::switch16(packet->window_size);

    const uint32_t header_size = (packet->header_len >> 4) * sizeof(uint32_t);
    uint8_t* payload = (uint8_t*)packet + header_size;
    uint payload_size = packet_info->size - header_size;
    const bool fin = flags & TCP_FLAG_FIN;

    // Unacceptable packet received, send an ACK to indicate where we're at
    if (!is_acceptable(SEG_SEQ, payload_size + fin)) // FIN consumes a sequence number
    {
        if (!(flags & TCP_FLAG_RST))
            send_ack(ipv4_packet, ethernet_packet);
        return;
    }

    // Now we are in window

    if (flags & TCP_FLAG_RST)
    {
        if (SEG_SEQ == tcb.RCV_NXT)
            close("Peer closed connection");
        else
            send_ack(ipv4_packet, ethernet_packet); // Challenge ACK
        return;
    }

    if (flags & TCP_FLAG_SYN)
    {
        send_ack(ipv4_packet, ethernet_packet); // Challenge ACK
        return;
    }

    if (!(flags & TCP_FLAG_ACK))
        return;

    // Data we did not send was acknowledged
    if (TCP::seq_before(tcb.SND_NXT, SEG_ACK))
    {
        send_ack(ipv4_packet, ethernet_packet);
        return;
    }

    if (!TCP::seq_before(SEG_ACK, tcb.SND_UNA)) // SND_UNA <= SEG_ACK
    {
        tcb.SND_UNA = SEG_ACK;

        // Ignore the window of segments older than the last one used
        if (TCP::seq_before(tcb.SND_WL1, SEG_SEQ) ||
            (tcb.SND_WL1 == SEG_SEQ && !TCP::seq_before(SEG_ACK, tcb.SND_WL2)))
        {
            tcb.SND_WND = SEG_WND;
            tcb.SND_WL1 = SEG_SEQ;
            tcb.SND_WL2 = SEG_ACK;
        }
    }

    // There is a hole before this segment. Ask for what is missing
    if (TCP::seq_before(tcb.RCV_NXT, SEG_SEQ))
    {
        add_ooo_segment(SEG_SEQ, fin, payload_size, payload);
        send_ack(ipv4_packet, ethernet_packet);
        return;
    }

    // Skip the data we already have
    const uint32_t old = tcb.RCV_NXT - SEG_SEQ;
    payload += old;
    payload_size -= old;

    if (payload_size || fin) // Data received
    {
        uint delivered_size = payload_size;
        bool ooo_fin = false;
        char* buf = (char*)malloc(payload_size); // Data to deliver to the listener
        memcpy(buf, payload, payload_size);
        uint32_t looking_for = tcb.RCV_NXT + payload_size;
        if (listener != nullptr && payload_size)
        {
            // Combine current packet and potential further packets we already received. Kinda ugly, will be changed
            // for a better approach that does not require allocating a big buffer TcpConnection will live outside
            // [net], allowing the usage of WaitQueue and streamed reads from the client
            uint n_ooo_packet_used = 0;
            for (const auto& ooo_segment : ooo_segments)
            {
                if (TCP::seq_before(looking_for, ooo_segment.seq))
                    break;

                ooo_fin |= ooo_segment.fin;
                if (TCP::seq_before(ooo_segment.seq + ooo_segment.size, looking_for))
                {
                    n_ooo_packet_used++;
                    continue;
                }
                // seq <= looking_for <= seq + size
                const uint32_t offset = looking_for - ooo_segment.seq;
                const uint32_t n = ooo_segment.size - offset;
                buf = (char*)realloc(buf, delivered_size + n);
                memcpy(buf + delivered_size, (char*)ooo_segment.payload + offset, n);
                delivered_size += n;
                looking_for += n;
                n_ooo_packet_used++;
            }
            remove_ooo_segments(n_ooo_packet_used);
        }

        tcb.RCV_NXT = looking_for + (fin | ooo_fin); // FIN consumes a sequence number
        send_ack(ipv4_packet, ethernet_packet, fin | ooo_fin);
        if (fin | ooo_fin)
            state = TCP::State::CLOSE_WAIT;

        // Trigger data received callback. It may delete this connection: do not use 'this' afterwards
        if (listener != nullptr && delivered_size)
            listener->on_data_received(buf, delivered_size);
        free(buf);
    }
}

void TcpConnection::handle_packet_fin_wait_1(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                             const Ethernet::packet_t* ethernet_packet)
{
    const auto flags = packet_info->packet->flags;

    if (flags & TCP_FLAG_FIN && flags & TCP_FLAG_ACK) // Peer confirms connection end
    {
        tcb.RCV_NXT++; // FIN consumes a sequence number

        // Acknowledge we received the confirmation and definitely close the connection
        send_ack(ipv4_packet, ethernet_packet);
        close();
        return;
    }

    handle_packet_unexpected(packet_info, ipv4_packet, ethernet_packet);
}

void TcpConnection::handle_packet_close_wait(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                             const Ethernet::packet_t* ethernet_packet)
{
    const auto flags = packet_info->packet->flags;

    if (flags == TCP_FLAG_ACK)
    {
        close();
        return;
    }

    handle_packet_unexpected(packet_info, ipv4_packet, ethernet_packet);
}

void TcpConnection::handle_packet_unexpected(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                             const Ethernet::packet_t* ethernet_packet)
{
    const auto flags = packet_info->packet->flags;
    const bool reset = flags & TCP_FLAG_RST;
    if (!reset)
    {
        // Not handled, force close connection
        Ethernet::packet_info_t response_info;
        auto buf = create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet, response_info);
        TCP::write_reset_header(buf, this);

        Network::send_packet(&response_info);
    }

    char error_message[100]{};
    if (reset)
        strcpy(error_message, "Peer closed connection");
    else
        sprintf(error_message, "Unknown TCP packet received. Flags: %x", flags);
    close(error_message);
}

void TcpConnection::handle_packet(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                  const Ethernet::packet_t* ethernet_packet)
{
    const auto flags = packet_info->packet->flags;

    if (flags & (TCP_FLAG_NS | TCP_FLAG_CWR | TCP_FLAG_URG)) // Not handled, force close connection
    {
        Ethernet::packet_info_t response_info;
        uint8_t* buf = create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet, response_info);
        TCP::write_reset_header(buf, this);

        Network::send_packet(&response_info);
        return;
    }

    switch (state)
    {
        case TCP::State::SYN_SENT:
            handle_packet_syn_sent(packet_info, ipv4_packet, ethernet_packet);
            break;
        case TCP::State::ESTABLISHED:
            handle_packet_established(packet_info, ipv4_packet, ethernet_packet);
            break;
        case TCP::State::FIN_WAIT_1:
            handle_packet_fin_wait_1(packet_info, ipv4_packet, ethernet_packet);
            break;
        case TCP::State::CLOSE_WAIT:
            handle_packet_close_wait(packet_info, ipv4_packet, ethernet_packet);
            break;
        default: // Not implemented yet
            handle_packet_unexpected(packet_info, ipv4_packet, ethernet_packet);
            break;
    }
}

TcpConnection* TcpConnection::port_used(uint16_t port)
{
    for (const auto connection : connections)
    {
        if (connection->port == port)
            return connection;
    }

    return nullptr;
}

void TcpConnection::send_fin()
{
    TCP::send_fin_ack(this);
    tcb.SND_NXT++; // FIN consumes a sequence number
    state = TCP::State::FIN_WAIT_1;
}

void TcpConnection::close_all_connections()
{
    for (const auto& connection : connections)
        if (connection->state == TCP::State::ESTABLISHED)
            connection->send_fin();

    auto is_closing = [] {
        for (const auto& connection : connections)
            if (connection->state == TCP::State::FIN_WAIT_1 || connection->state == TCP::State::CLOSE_WAIT)
                return true;
        return false;
    };

    // The network process does not run anymore. Do not rely on ticks, interrupts may be disabled
    const uint64_t start = System::rdtsc();
    while (is_closing() && PIT::cycles_to_us(System::rdtsc() - start) < CLOSE_TIMEOUT_US)
        Network::poll();
}

void TcpConnection::send_data(const void* data, uint16_t size)
{
    // Connection not ready, save enqueue packet and initialize
    if (state == TCP::State::CLOSED)
    {
        start_packet.data = data;
        start_packet.size = size;
        // Resolve hostname
        if (!memcmp(Network::null_ip, peer_ip, IPV4_ADDR_LEN))
            DNS::resolve_hostname(hostname, this);
        else initialize(); // Initiate handshake
    }
    else // Send data
    {
        TCP::send_data(data, size, this);
        tcb.SND_NXT += size;
        delete[] (char*)data;
    }
}

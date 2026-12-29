#include "TcpConnection.h"

#include "DNS.h"
#include "../utils/Endianness.h"
#include "Network.h"
#include "../core/fb.h"
#include "../core/memory/memory.h"
#include "../core/PIT.h"
#include "../core/system.h"

#define CLOSE_TIMEOUT_US 1000000 // Maximum time spent closing connections upon shutdown

list<TcpConnection*> TcpConnection::connections = {};

void TcpConnection::acknowledge(const TCP::packet_info_t* packet_info, uint8_t* response_buf, bool fin)
{
    auto payload_size = packet_info->size - (packet_info->packet->header_len >> 4) * sizeof(uint32_t);
    ack_num = Endianness::switch32(packet_info->packet->seq_num) + payload_size; // Set next expected packet;
    if (packet_info->packet->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) // SYN and FIN consume a sequence number
        ack_num++;
    TCP::write_ack_header(response_buf, this, fin);
}

uint8_t* TcpConnection::create_packet_response(uint16_t payload_size, const IPV4::packet_t* ipv4_packet,
                                               const Ethernet::packet_t* ethernet_packet,
                                               Ethernet::packet_info_t& response_info)
{
    return IPV4::create_packet(payload_size, IPV4_PROTOCOL_TCP, ipv4_packet->header.saddr,
                               (uint8_t*)ethernet_packet->header.src, response_info);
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
}

void TcpConnection::initialize()
{
    state = TCP::State::SYN_SENT;
    TCP::send_sync(this);
}

void TcpConnection::handle_packet(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                  const Ethernet::packet_t* ethernet_packet)
{
    auto packet = packet_info->packet;
    auto flags = packet->flags;

    if (flags & (TCP_FLAG_NS | TCP_FLAG_CWR | TCP_FLAG_URG)) // Not handled, force close connection
    {
        Ethernet::packet_info_t response_info;
        auto buf = create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet, response_info);
        TCP::write_reset_header(buf, this);

        Network::send_packet(&response_info);
        return;
    }

    if (flags & TCP_FLAG_SYN && flags & TCP_FLAG_ACK && state == TCP::State::SYN_SENT) // SYN response
    {
        seq_num++; // We are about to send a new packet, update seq
        Ethernet::packet_info_t response_info;
        acknowledge(
            packet_info, create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet, response_info));
        state = TCP::State::ESTABLISHED;

        Network::send_packet(&response_info);

        // Now that connection is established, send the first packet
        send_data(start_packet.data, start_packet.size);
        start_packet = {}; // send_data freed it
        return;
    }
    if (flags == TCP_FLAG_ACK && state == TCP::State::CLOSE_WAIT)
    {
        close();
        return;
    }
    if (flags & TCP_FLAG_FIN && flags & TCP_FLAG_ACK && state == TCP::State::FIN_WAIT_1) // Peer confirms connection end
    {
        // Acknowledge we received the confirmation and definitely close the connection
        Ethernet::packet_info_t response_info;
        acknowledge(
            packet_info, create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet, response_info));

        Network::send_packet(&response_info);

        close();
        return;
    }
    if (flags == (TCP_FLAG_RST | TCP_FLAG_ACK) && state == TCP::State::SYN_SENT)
    // Peer port is very likely to be closed
    {
        char error_msg[100]{};
        sprintf(error_msg, "TCP handshake with %d.%d.%d.%d on port %d failed", peer_ip[0], peer_ip[1],
                peer_ip[2], peer_ip[3], peer_port);

        close(error_msg);
        return;
    }
    if (flags & TCP_FLAG_ACK && state == TCP::State::ESTABLISHED)
    {
        auto header_size = (packet->header_len >> 4) * sizeof(uint32_t);
        auto payload = (uint8_t*)packet + header_size;
        auto payload_size = packet_info->size - header_size;

        bool fin = flags & TCP_FLAG_FIN;
        if (payload_size || fin) // Data received
        {
            Ethernet::packet_info_t response_info;
            auto response_buf = create_packet_response(TCP::get_header_size(), ipv4_packet, ethernet_packet,
                                                       response_info);
            acknowledge(packet_info, response_buf, fin);
            if (fin)
                state = TCP::State::CLOSE_WAIT;

            Network::send_packet(&response_info);

            // Trigger data received callback
            if (listener != nullptr && payload_size)
                listener->on_data_received(payload, payload_size);
        }

        return;
    }

    bool reset = flags & TCP_FLAG_RST;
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
    seq_num++; // FIN consumes a sequence number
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

TcpConnection* TcpConnection::reset_response_connection(uint8_t peer_ip[IPV4_ADDR_LEN], uint16_t peer_port,
                                                        uint32_t peer_seq_num)
{
    auto connection = new TcpConnection(peer_ip, peer_port);
    connection->ack_num = peer_seq_num + 1;
    return connection;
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
        seq_num += size;
        delete[] (char*)data;
    }
}

#ifndef TCPCONNECTION_H
#define TCPCONNECTION_H
#include <stdint.h>

#include "Network.h"
#include "TCPListener.h"
#include "TCP.h"
#include "../utils/list.h"

class TcpConnection
{
public:
    struct packet
    {
        const void* data = nullptr;
        uint16_t size = 0;
    };

    typedef struct packet packet_t;

private:
    struct ooo_seg
    {
        bool fin;
        uint32_t seq;
        uint32_t size;
        void* payload;
    };

    friend class TCP;
    const char* hostname;
    uint16_t port = Network::random_ephemeral_port();
    uint16_t peer_port;
    uint8_t ip[IPV4_ADDR_LEN]{};
    uint8_t peer_ip[IPV4_ADDR_LEN]{};
    TCP::State state = TCP::State::CLOSED;
    TCP::TCB tcb;
    TCP_listener* listener = nullptr; // Listener to send callbacks to
    list<ooo_seg> ooo_segments;
    uint32_t ooo_segments_total_size = 0;

    packet_t start_packet; // Packet to send when handhsake is completed

    static list<TcpConnection*> connections; // List of all connections

    void add_ooo_segment(uint32_t seq, bool fin, uint32_t size, const void* payload);

    void remove_ooo_segments(uint num_segments);

    void acknowledge(uint8_t* response_buf, bool fin = false);

    // Answers a received packet with an ACK, containing SND_NXT and RCV_NXT
    void send_ack(const IPV4::packet_t* ipv4_packet, const Ethernet::packet_t* ethernet_packet, bool fin = false);

    // Whether a segment starts or ends in the receive window (RFC 9293, 3.10.7.4, first check)
    [[nodiscard]] bool is_acceptable(uint32_t seq, uint32_t len) const;

    // Starts closing the connection, by telling the peer that we have no more data to send
    void send_fin();

    // Creates a buffer set up to respond to a received packet
    [[nodiscard]] static uint8_t* create_packet_response(uint16_t payload_size, const IPV4::packet_t* ipv4_packet,
                                                         const Ethernet::packet_t* ethernet_packet,
                                                         Ethernet::packet_info_t& response_info);


    void handle_packet_syn_sent(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                const Ethernet::packet_t* ethernet_packet);

    void handle_packet_established(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                   const Ethernet::packet_t* ethernet_packet);

    void handle_packet_fin_wait_1(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                  const Ethernet::packet_t* ethernet_packet);

    void handle_packet_close_wait(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                  const Ethernet::packet_t* ethernet_packet);

    // Packet that the current state does not handle: reset and close the connection
    void handle_packet_unexpected(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                                  const Ethernet::packet_t* ethernet_packet);

public:
    TcpConnection(uint8_t peer_ip[IPV4_ADDR_LEN], uint16_t peer_port);

    TcpConnection(const char* hostname, uint16_t peer_port);

    void set_listener(TCP_listener* listener);

    ~TcpConnection();

    void initialize();

    void handle_packet(const TCP::packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                       const Ethernet::packet_t* ethernet_packet);

    [[nodiscard]] static TcpConnection* port_used(uint16_t port);

    static void close_all_connections();

    void send_data(const void* data, uint16_t size);

    void close(const char* error_message = nullptr);

    [[nodiscard]] const uint8_t* get_peer_ip() const;

    [[nodiscard]] uint16_t get_peer_port() const;

    [[nodiscard]] const char* get_hostname() const;

    void on_hostname_resolved(const uint8_t peer_ip[IPV4_ADDR_LEN]);
};


#endif //TCPCONNECTION_H

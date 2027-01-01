#ifndef TCP_H
#define TCP_H

#include <stdint.h>
#include <kstddef.h>

#include "IPV4.h"
#include "NetworkConsts.h"

#define DEFAULT_TCP_WINDOW_SIZE 0xFFFF

#define TCP_FLAG_FIN  0x01  // Finish: No more data from sender
#define TCP_FLAG_SYN  0x02  // Synchronize sequence numbers
#define TCP_FLAG_RST  0x04  // Reset the connection
#define TCP_FLAG_PSH  0x08  // Push function (promptly deliver to app)
#define TCP_FLAG_ACK  0x10  // Acknowledgment field significant
#define TCP_FLAG_URG  0x20  // Urgent pointer field significant
#define TCP_FLAG_ECE  0x40  // ECN-Echo (RFC 3168, congestion control)
#define TCP_FLAG_CWR  0x80  // Congestion Window Reduced (RFC 3168)
#define TCP_FLAG_NS   0x100 // ECN Nonce Concealment Protection (RFC 3540)

#define TCP_OPTION_END_OF_LIST 0
#define TCP_OPTION_NO_OPERATION 1
#define TCP_OPTION_MSS 2

#define TCP_OPTION_LENGTH_MSS 4

class TcpConnection;

class TCP
{
    friend class TcpConnection;

    struct TCB
    {
        uint32_t SND_UNA = 0; // oldest unacknowledged sequence number
        uint32_t SND_NXT = 0; // next sequence number to be sent
        uint32_t RCV_NXT = 0; // next sequence number expected on an incoming segment, and is the left or lower edge of the receive window
        uint32_t ISS = 0; // initial send sequence number
        uint32_t IRS = 0; // initial receive sequence number
        uint32_t RCV_WND = DEFAULT_TCP_WINDOW_SIZE; // receive window
        uint32_t SND_WL1 = 0; // segment sequence number used for last window update
        uint32_t SND_WL2 = 0; // segment acknowledgment number used for last window update
        uint32_t SND_WND = 0; // send window
    };

public:
    enum class State
    {
        LISTEN,
        SYN_SENT,
        SYN_RECEIVED,
        ESTABLISHED,
        FIN_WAIT_1,
        FIN_WAIT_2,
        CLOSE_WAIT,
        CLOSING,
        LAST_ACK,
        TIME_WAIT,
        CLOSED
    };

    struct pseudo_header
    {
        uint32_t src_ip;
        uint32_t dest_ip;
        uint8_t reserved;
        uint8_t protocol;
        uint16_t tcp_len;
    } __attribute__((packed));

    typedef struct pseudo_header pseudo_header_t;

    struct header
    {
        uint16_t src_port;
        uint16_t dest_port;
        uint32_t seq_num;
        uint32_t ack_num;
        uint8_t header_len;
        uint8_t flags;
        uint16_t window_size;
        uint16_t checksum;
        uint16_t urgent_pointer;
        uint32_t options[];
    } __attribute__((packed));

    typedef struct header header_t;

    struct packet_info
    {
        header_t* packet;
        size_t size;
    };

    typedef struct packet_info packet_info_t;

    [[nodiscard]] static size_t get_header_size();

private:

    static void write_header(uint8_t* buf, const TcpConnection* connection, uint8_t flags, uint16_t data_size,
                             const void* options = nullptr, uint options_size = 0);

    static void write_sync_header(uint8_t* buf, const TcpConnection* connection);

    static void write_ack_header(uint8_t* buf, const TcpConnection* connection, bool fin = false);

    static void write_reset_header(uint8_t* buf, const TcpConnection* connection);

    static void write_fin_ack_header(uint8_t* buf, const TcpConnection* connection);

    static void write_push_ack_header(uint8_t* buf, const TcpConnection* connection, uint16_t data_size);

    static uint16_t compute_checksum(const header_t* header, uint32_t dest_ip, uint16_t payload_size);

    static void send_fin_ack(const TcpConnection* connection);

    static void fill_pseudo_header(pseudo_header_t& pseudo_header, const header_t* header, uint32_t dest_ip, uint16_t payload_size);

    static void send_sync(const TcpConnection* connection);

    [[nodiscard]] static bool packet_valid(const packet_info_t* packet_info);
public:
    static void handle_packet(const packet_info_t* packet_info, const IPV4::packet_t* ipv4_packet,
                              const Ethernet::packet_t* ethernet_packet);

    static void send_data(const void* data, uint16_t data_size, const TcpConnection* connection);

    /** @return Maximum Segment Size to announce to the peer, i.e. the most data it can send us per segment */
    static uint16_t get_announced_mss();

    [[nodiscard]]
    static bool seq_before(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
};

#endif //TCP_H

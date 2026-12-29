#ifndef NETWORK_H
#define NETWORK_H
#include "E1000.h"
#include "NetworkConsts.h"

class Network
{
    static E1000* nic;
    static bool ip_received;

    [[noreturn]] static void rx_loop(); // Entry point of the process handling received packets

public:
    static uint8_t ip[IPV4_ADDR_LEN];

    static uint8_t null_ip[IPV4_ADDR_LEN];

    static const uint8_t broadcast_ip[IPV4_ADDR_LEN];

    static const uint8_t broadcast_mac[MAC_ADDR_LEN];

    static uint8_t gateway_ip[IPV4_ADDR_LEN];

    static uint8_t mac[MAC_ADDR_LEN];

    static uint8_t null_mac[MAC_ADDR_LEN];

    static uint8_t gateway_mac[MAC_ADDR_LEN];

    static uint8_t subnet_mast[IPV4_ADDR_LEN];

    static void init();

    static void run();

    // Whether the network card was started, i.e. whether packets can be sent
    [[nodiscard]] static bool is_up();

    /** Handles received packets without waiting for the network process to run. Must be called in the kernel section */
    static void poll();

    static void send_packet(const Ethernet::packet_info* packet);

    /*** Compute Internet Checksum for "count" bytes
     *         beginning at location "addr".
     * Taken from https://tools.ietf.org/html/rfc1071
     ***/
    static uint16_t checksum(const void* addr, size_t count);

    [[nodiscard]] static uint32_t generate_random_id32();

    [[nodiscard]] static uint32_t generate_random_id16();

    [[nodiscard]] static uint16_t checksum_add(uint16_t checksum1, uint16_t checksum2);

    [[nodiscard]] static uint16_t random_ephemeral_port();

    static void on_ip_received(const uint8_t ip[IPV4_ADDR_LEN], const uint8_t gateway_ip[IPV4_ADDR_LEN]);

    static void on_gateway_mac_received(const uint8_t mac[MAC_ADDR_LEN]);
};


#endif //NETWORK_H

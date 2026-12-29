#ifndef SOCKETLISTENER_H
#define SOCKETLISTENER_H
#include <stdint.h>


class TcpConnection;

/**
 * Interface for any class that listen to a certain connection.
 * This allows to automatically call some callbacks when certain connection events occur
 */
class TCP_listener
{
protected:
    TcpConnection* connection;

public:
    TCP_listener(uint8_t peer_ip[IPV4_ADDR_LEN], uint16_t peer_port);

    TCP_listener(const char* hostname, uint16_t peer_port);

    virtual ~TCP_listener();

    // Callback when a packet is received
    virtual void on_data_received(void* packet, uint16_t packet_size) = 0;

    /**
     * Callback when the connection is terminated
     * @param error_message message describing the error that occurred, nullptr if no error
     */
    virtual void on_connection_terminated(const char* error_message) = 0;
};


#endif //SOCKETLISTENER_H

#include "TcpConnection.h"
#include "TCPListener.h"

TCP_listener::TCP_listener(uint8_t peer_ip[IPV4_ADDR_LEN], uint16_t peer_port) : connection(new TcpConnection{peer_ip, peer_port})
{
    connection->set_listener(this);
}

TCP_listener::TCP_listener(const char* hostname, uint16_t peer_port) : connection(new TcpConnection{hostname, peer_port})
{
    connection->set_listener(this);
}

TCP_listener::~TCP_listener()
{
    delete connection;
}

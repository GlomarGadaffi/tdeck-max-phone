#pragma once
// Host stand-in for lwIP's socket API, used only by sip_auth_uac_test. The
// real tincan_uac.cpp is compiled against it, and every socket call is
// redirected to a scripted fake -- no real network, no real time.
//
// The standard and platform headers come first so that the renames below
// only ever touch tincan_uac.cpp's own calls.
#include <functional>
#include <memory>
#include <string>
#if defined(_WIN32)
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <cstddef>

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x40
#endif

int fake_socket();
int fake_sendto(int sock, const void *data, size_t len);
int fake_recvfrom(int sock, void *buf, size_t len, int flags);

#define socket(af, type, proto) fake_socket()
#define bind(s, addr, len) 0
#define setsockopt(s, level, name, val, len) ((void)(val), 0)
#define close(s) ((void)0)
#define sendto(s, data, len, flags, to, tolen) fake_sendto(s, data, len)
#define recvfrom(s, buf, len, flags, from, fromlen) fake_recvfrom(s, buf, len, flags)

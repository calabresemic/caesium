#ifndef NET_READY_H
#define NET_READY_H

/** Record that Ethernet got (true) or lost (false) its IP address. */
void markNetworkUp(bool up);

/** True once the IP address has been held for NETWORK_SETTLE_S seconds. */
bool networkSettled();

#endif // NET_READY_H

// Not counted: the harness entry point. Usage: dmq_receiver <listenPort> <senderPort>

#include "ReceiverApp.h"
#include "Harness.h"

int main(int argc, char* argv[])
{
#ifdef _WIN32
    dmq::util::NetworkContext winsock;
#endif
    return RunReceiver<ReceiverApp>(PortArg(argc, argv, 1), PortArg(argc, argv, 2));
}

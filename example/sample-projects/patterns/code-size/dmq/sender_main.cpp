// Not counted: the harness entry point. Usage: dmq_sender <listenPort> <receiverPort>

#include "SenderApp.h"
#include "Harness.h"

int main(int argc, char* argv[])
{
#ifdef _WIN32
    dmq::util::NetworkContext winsock;
#endif
    return RunSender<SenderApp>(PortArg(argc, argv, 1), PortArg(argc, argv, 2));
}

// Not counted: the harness entry point. Usage: hand_sender <listenPort> <receiverPort>

#include "SenderApp.h"
#include "Harness.h"

int main(int argc, char* argv[])
{
    return RunSender<SenderApp>(PortArg(argc, argv, 1), PortArg(argc, argv, 2));
}

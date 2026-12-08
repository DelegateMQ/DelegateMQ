// Not counted: the harness entry point. Usage: hand_receiver <listenPort> <senderPort>

#include "ReceiverApp.h"
#include "Harness.h"

int main(int argc, char* argv[])
{
    return RunReceiver<ReceiverApp>(PortArg(argc, argv, 1), PortArg(argc, argv, 2));
}

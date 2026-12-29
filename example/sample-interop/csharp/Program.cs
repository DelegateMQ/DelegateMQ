// Program.cs — C# client for DelegateMQ cross-language interop demonstration.
//
// This application receives sensor data from and sends commands to a C++ server 
// using the DelegateMQ native core DLL and the DmqDataBus C# wrapper.
//
// Requirements:
// - DmqInterop.dll must be built and copied to the application output directory.
// - MessagePack NuGet package.

using System;
using System.Threading;
using DelegateMQ.Interop;
using MessagePack;

namespace CsharpSample
{
    // 1. Define Data Structures (Must match C++ MSGPACK_DEFINE order)
    [MessagePackObject]
    public class SensorData
    {
        [Key(0)] public int Id { get; set; }
        [Key(1)] public float Value { get; set; }
    }

    [MessagePackObject]
    public class Command
    {
        [Key(0)] public int PollingRateMs { get; set; }
    }

    class Program
    {
        // Configuration: Match these with the C++ Server settings
        const string ServerHost = "127.0.0.1";
        const int DataRecvPort = 8000; // Server's multicast PUB port
        const int CmdSendPort = 8001;  // Server's unicast SUB port for this client (Python uses 8002)
        const string MulticastGroup = "239.1.1.50"; // Must match C++ server and Python client

        // Topic IDs (Must match C++ and Python definitions)
        const ushort SensorDataId = 100;
        const ushort CommandId = 101;

        // Counted by the callbacks, reported at the end of a timed run
        static int s_sensorCount;
        static int s_ackedCount;

        /// Usage: CsharpSample [seconds]. With no argument it runs until Ctrl+C.
        static int Main(string[] args)
        {
            int duration = 0;
            if (args.Length > 0 && (!int.TryParse(args[0], out duration) || duration < 0))
            {
                Console.WriteLine("Usage: CsharpSample [seconds]");
                return 1;
            }
            Console.WriteLine("Starting C# Interop Sample...");

            // Ctrl+C ends the loop below, so `using` stops the native threads
            using var stop = new ManualResetEventSlim(false);
            Console.CancelKeyPress += (_, e) =>
            {
                e.Cancel = true;
                stop.Set();
            };

            // 2. Initialize the DataBus wrapper
            // Note: DmqDataBus is IDisposable and will shut down native threads when disposed.
            using var bus = new DmqDataBus();

            // 3. Setup: Register interest and start transport
            // The wrapper handles MessagePack deserialization automatically.
            bus.RegisterCallback<SensorData>(SensorDataId, (data) =>
            {
                Interlocked.Increment(ref s_sensorCount);
                Console.WriteLine($"[RECV] SensorData: id={data.Id} val={data.Value}");
            });

            // Delivery outcome of each sent command, matched to Send() by sequence number.
            bus.RegisterStatusCallback((remoteId, seq, status) =>
            {
                switch (status)
                {
                    case SendStatus.Acked:
                        Interlocked.Increment(ref s_ackedCount);
                        Console.WriteLine($"[ACK]  Command seq={seq} acknowledged by server");
                        break;
                    case SendStatus.Timeout:
                        Console.WriteLine($"[WARN] Command seq={seq} not acknowledged yet; retrying");
                        break;
                    case SendStatus.DeliveryFailed:
                        Console.WriteLine($"[FAIL] Command seq={seq} not delivered after retries (is the server running?)");
                        break;
                }
            });

            // Every error: the native core's (e.g. Transport when a port can't be bound),
            // the C++ library's (Library), rejected incoming frames (Receive, rate-limited)
            // and exceptions in our own callbacks (Callback, e.g. a SensorData payload
            // that fails to deserialize).
            bus.RegisterErrorCallback((code, remoteId, message) =>
            {
                Console.WriteLine($"[ERROR] {code} (remote ID {remoteId}): {message}");
            });

            // The C++ library's log lines (DMQ_LOG_*); without this they go to stdout.
            bus.RegisterLogCallback((level, tag, message) =>
            {
                Console.WriteLine($"[LOG]  {level} {tag}: {message}");
            });

            // Commands are reliable by default: tracked until the server ACKs them and
            // resent on timeout (defaults: 2 s timeout, 3 retries). To change:
            // bus.SetReliability(timeoutMs: 1000, maxRetries: 5);

            // Node ID sent in every header. The C# and Python clients send the same
            // command IDs to one server, so each needs its own ID for the server's
            // duplicate filter to tell them apart.
            bus.SetNodeId(10);

            try
            {
                // Start the background native receive loop
                bus.Start(ServerHost, DataRecvPort, CmdSendPort, MulticastGroup);
            }
            catch (Exception ex)
            {
                Console.WriteLine($"ERROR: {ex.Message}");
                return 1;
            }

            // 4. Main Loop: Toggle server polling rate every 5 seconds
            Console.WriteLine("Running polling rate toggle loop (Press Ctrl+C to exit)...");
            int pollingRate = 250;
            var deadline = DateTime.UtcNow.AddSeconds(duration);
            while (!stop.IsSet && (duration == 0 || DateTime.UtcNow < deadline))
            {
                var cmd = new Command { PollingRateMs = pollingRate };

                // Send serialized command to the C++ server via the DLL; the returned
                // sequence number tags its status callbacks. A send that fails at once
                // throws; its cause also reaches the error callback.
                try
                {
                    ushort seq = bus.Send(CommandId, cmd);
                    Console.WriteLine($"[SEND] Command seq={seq}: pollingRateMs={cmd.PollingRateMs}");
                }
                catch (Exception ex)
                {
                    Console.WriteLine($"[FAIL] Command not sent: {ex.Message}");
                }

                // Toggle between 250 and 1000ms
                pollingRate = (pollingRate == 250) ? 1000 : 250;

                // Wait 5 s before the next command, or less at the end of a timed run
                int waitMs = duration == 0 ? 5000
                    : (int)Math.Clamp((deadline - DateTime.UtcNow).TotalMilliseconds, 0, 5000);
                stop.Wait(waitMs);
            }

            // A command still awaiting its ACK is reported as DeliveryFailed here
            bus.Stop();

            // A timed run fails if either direction didn't work
            Console.WriteLine($"Received {s_sensorCount} sensor messages, {s_ackedCount} commands acknowledged");
            return (s_sensorCount > 0 && s_ackedCount > 0) ? 0 : 1;
        }
    }
}

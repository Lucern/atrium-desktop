using System.IO.Pipes;
using System.Text.Json.Nodes;
using Atrium.Settings;

internal static class CoreClientConcurrencyTests
{
    public static async Task RunAsync()
    {
        if (!OperatingSystem.IsWindows()) return;

        string dir = Path.Combine(Path.GetTempPath(), "Atrium-CoreClient-Race-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(dir);
        try
        {
            string settingsPath = Path.Combine(dir, "settings.json");
            await File.WriteAllTextAsync(settingsPath, new BarSettings().ToJson().ToJsonString());

            for (int round = 0; round < 30; round++)
            {
                bool withServer = (round % 2) == 0;
                string pipeName = $"Atrium.RaceTest.{Environment.ProcessId}.{round}.{Guid.NewGuid():N}";
                string lifecyclePipe = pipeName + ".Lifecycle";
                using var serverReady = new ManualResetEventSlim(false);
                using var serverStop = new CancellationTokenSource();
                var serverTask = withServer
                    ? Task.Run(() => RunStallingPipeServerAsync(pipeName, serverReady, serverStop.Token))
                    : Task.CompletedTask;

                if (withServer)
                    serverReady.Wait(TimeSpan.FromSeconds(2));

                var client = new CoreClient(
                    pipeName: pipeName,
                    settingsPath: settingsPath,
                    expectedServerExe: Environment.ProcessPath,
                    writeFileOverride: _ => null,
                    lifecyclePipeName: lifecyclePipe);

                if (withServer)
                {
                    await client.ConnectAsync(500);
                }

                using var gate = new ManualResetEventSlim(false);
                var tasks = new List<Task>
                {
                    RunRacer(gate, () => client.ConnectAsync(250)),
                    RunRacer(gate, () => client.ConnectAsync(250)),
                    RunRacer(gate, client.GetAsync),
                    RunRacer(gate, () => client.CommitAsync(new BarSettings())),
                    RunRacer(gate, () => client.RequestLifecycleAsync(new JsonObject { ["cmd"] = "ping" }, 200)),
                    RunRacer(gate, () => { client.Disconnect(); return Task.CompletedTask; }),
                    RunRacer(gate, () => { client.Dispose(); return Task.CompletedTask; }),
                    RunRacer(gate, () => { client.Dispose(); return Task.CompletedTask; }),
                };

                gate.Set();
                await Task.WhenAll(tasks).WaitAsync(TimeSpan.FromSeconds(5));

                // Post-dispose calls must return cleanly without throwing ObjectDisposedException or hanging.
                if (await client.ConnectAsync(50))
                    throw new InvalidOperationException("ConnectAsync succeeded after Dispose.");
                if (await client.RequestLifecycleAsync(new JsonObject { ["cmd"] = "ping" }, 50) != null)
                    throw new InvalidOperationException("RequestLifecycleAsync succeeded after Dispose.");
                client.Dispose();

                serverStop.Cancel();
                await serverTask.WaitAsync(TimeSpan.FromSeconds(3));
            }
        }
        finally
        {
            try { Directory.Delete(dir, recursive: true); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
    }

    private static Task RunRacer(ManualResetEventSlim gate, Func<Task> action)
    {
        return Task.Run(async () =>
        {
            gate.Wait();
            try
            {
                await action();
            }
            catch (ObjectDisposedException ex)
            {
                throw new InvalidOperationException("Uncaught ObjectDisposedException escaped CoreClient.", ex);
            }
        });
    }

    private static async Task RunStallingPipeServerAsync(string pipeName, ManualResetEventSlim ready, CancellationToken ct)
    {
        if (!OperatingSystem.IsWindows()) return;
        try
        {
            using var server = new NamedPipeServerStream(
                pipeName,
                PipeDirection.InOut,
                4,
                PipeTransmissionMode.Message,
                PipeOptions.Asynchronous);
            ready.Set();
            await server.WaitForConnectionAsync(ct);
            // Hold the connected pipe briefly so in-flight ConnectAsync/RequestAsync race Dispose().
            await Task.Delay(50, ct);
        }
        catch (OperationCanceledException) { }
        catch (IOException) { }
    }
}

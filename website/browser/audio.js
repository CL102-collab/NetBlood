// Keep Web Audio on the browser thread while the game and its mixer use pthreads.
export function createBrowserAudio({ onError = console.warn } = {}) {
    let context;
    let worklet;
    let playback;
    let closed = false;

    try {
        context = new AudioContext({ latencyHint: "interactive" });
        if (!context.audioWorklet) {
            onError("AudioWorklet is unavailable in this browser context.");
            void context.close().catch(() => {});
            context = undefined;
        }
    } catch (error) {
        onError(`Web Audio could not start: ${error.message}`);
    }

    function resume() {
        if (!closed && context?.state === "suspended") {
            void context.resume().catch(() => {});
        }
    }

    if (context) {
        resume();
        window.addEventListener("pointerdown", resume, true);
        window.addEventListener("keydown", resume, true);
    }

    function stop() {
        if (playback?.node) {
            playback.node.disconnect();
            playback.node.port.close();
        }
        playback = undefined;
    }

    return {
        get sampleRate() {
            return closed ? 0 : (context?.sampleRate ?? 0);
        },
        start(buffer, cursorsOffset, samplesOffset, capacity, channels, generation) {
            if (closed || !context) return;
            stop();
            const pending = {};
            playback = pending;
            worklet ??= context.audioWorklet.addModule(new URL("./audio-worklet.js", import.meta.url));

            void worklet.then(() => {
                if (playback !== pending) return;
                const node = new AudioWorkletNode(context, "netblood-audio", {
                    numberOfInputs: 0,
                    numberOfOutputs: 1,
                    outputChannelCount: [channels],
                    processorOptions: { buffer, cursorsOffset, samplesOffset, capacity, channels, generation },
                });
                pending.node = node;
                node.addEventListener("processorerror", () => onError("The game audio processor stopped."), { once: true });
                node.connect(context.destination);
                resume();
            }).catch(error => {
                if (playback === pending) onError(`The game audio processor could not start: ${error.message}`);
            });
        },
        stop,
        close() {
            if (closed) return;
            closed = true;
            stop();
            if (context) {
                window.removeEventListener("pointerdown", resume, true);
                window.removeEventListener("keydown", resume, true);
                void context.close().catch(() => {});
            }
        },
    };
}

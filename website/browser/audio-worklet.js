class GameAudioProcessor extends AudioWorkletProcessor {
    constructor({ processorOptions }) {
        super();
        const { buffer, cursorsOffset, samplesOffset, capacity, channels, generation } = processorOptions;
        this.cursors = new Int32Array(buffer, cursorsOffset, 2);
        this.samples = new Int16Array(buffer, samplesOffset, capacity * channels);
        this.frameMask = capacity - 1;
        this.channels = channels;
        this.generation = generation;
    }

    process(_inputs, [output]) {
        const read = Atomics.load(this.cursors, 0);
        const write = Atomics.load(this.cursors, 1);
        if ((read & ~this.frameMask) !== this.generation || (write & ~this.frameMask) !== this.generation) {
            return false;
        }

        const frames = Math.min((write - read) & this.frameMask, output[0].length);
        for (let frame = 0; frame < frames; ++frame) {
            const offset = ((read + frame) & this.frameMask) * this.channels;
            for (let channel = 0; channel < this.channels; ++channel) {
                output[channel][frame] = this.samples[offset + channel] / 32768;
            }
        }

        if (frames === 0) return true;
        const next = this.generation | ((read + frames) & this.frameMask);
        if (Atomics.compareExchange(this.cursors, 0, read, next) !== read) {
            for (const channel of output) channel.fill(0);
            return false;
        }
        Atomics.notify(this.cursors, 0, 1);
        return true;
    }
}

registerProcessor("netblood-audio", GameAudioProcessor);

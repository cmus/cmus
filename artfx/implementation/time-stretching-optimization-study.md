# Study: Optimizing Real-Time Audio Time-Stretching for CPU Efficiency and Quality

This study investigates the techniques and architectural choices required to implement high-quality, variable-rate playback (Time-Stretching) while minimizing computational overhead.

---

## 1. Overview of Time-Scale Modification (TSM)

Time-Scale Modification (TSM) aims to alter the duration of an audio signal without affecting its pitch. In real-time systems like `cmus`, the goal is to achieve this with minimal latency and CPU impact.

### 1.1 Time-Domain vs. Frequency-Domain
- **Time-Domain (SOLA/WSOLA)**: Works by re-aligning and overlapping waveform segments.
    - *Pros*: Extremely CPU efficient; maintains perfect phase for monophonic signals.
    - *Cons*: Can introduce "phaseiness" or "chorusing" in polyphonic music; struggles with extreme stretch factors.
- **Frequency-Domain (Phase Vocoder)**: Uses Short-Time Fourier Transforms (STFT) to manipulate phase and magnitude in the spectral domain.
    - *Pros*: High quality for polyphonic signals and large stretch factors.
    - *Cons*: Extremely CPU intensive (FFT/IFFT overhead); introduces "transient smearing" (softening of drums/attacks).

---

## 2. CPU Optimization Strategies

### 2.1 Vectorization (SIMD)
The most expensive part of time-domain TSM (like WSOLA) is the **Search Phase**, where the algorithm calculates the similarity (SAD or Cross-Correlation) between segments.
- **Approach**: Utilize SIMD instructions (SSE, AVX, NEON) to process multiple audio samples in a single clock cycle.
- **Impact**: Calculating the Sum of Absolute Differences (SAD) can be accelerated by 4x–8x using vectorized instructions.

### 2.2 Lookup Tables (LUTs)
Mathematical functions like `cos()` (for Hann/Hamming windows) or `log/exp` (for decibel scaling) are expensive if calculated per sample.
- **Approach**: Pre-compute windowing functions into a table during initialization.
- **Impact**: Reduces windowing overhead to a simple memory fetch and multiply operation.

### 2.3 Fixed-Point vs. Floating-Point
- **Floating-Point**: Easier to implement and prevents clipping/overflow.
- **Fixed-Point**: Historically preferred for mobile/embedded systems. On modern x86/ARM CPUs, floating-point units (FPUs) are often as fast as integer units, but fixed-point can still save power and cache bandwidth.

### 2.4 Hierarchical Search
Instead of searching every possible offset in the `search_range`:
- **Approach**: Use a decimation strategy. Perform a "coarse" search on downsampled audio (e.g., search every 4th sample), then perform a "fine" search in the immediate vicinity of the best coarse match.
- **Impact**: Drastically reduces the number of operations in the search loop.

---

## 3. Quality Optimization and Limitations

### 3.1 Transient Preservation
One of the greatest challenges in TSM is preventing the "softening" of percussive hits (transients).
- **Optimization**: Implement a simple energy-peak detector. When a transient is detected, the algorithm can bypass the overlap-add process for that specific frame to ensure the "attack" remains sharp.
- **Limitation**: Real-time transient detection adds latency, as the system must "look ahead" to see the upcoming peak.

### 3.2 Phase Coherence
In stereo signals, if the Left and Right channels are processed independently, the stereo image can drift or "collapse."
- **Optimization**: Always calculate the alignment (search) based on a mono-downmix or a primary channel, and apply the same shift to both channels to maintain inter-channel phase relationship.

### 3.3 Spectral Leakage
Using a simple linear cross-fade results in audible "thumps" or "clicks" at the window boundaries.
- **Optimization**: Use Raised Cosine (Hann) or Blackman-Harris windows. These ensure the signal and its derivative approach zero at the boundaries, eliminating spectral "splatter."

---

## 4. Analysis of Real-Time Constraints

Real-time systems must operate within a "Budget":
- At 44.1kHz, a 1024-sample buffer must be processed in under **23.2ms**. 
- **Latency vs. Stability**: Larger internal buffers (like the 200ms buffer in our cmus implementation) provide stability against CPU spikes but increase the "response time" when a user changes the speed setting.

---

## 5. Future Directions: Neural TSM
Recent research into Neural TSM (using WaveNet or GANs) offers near-perfect quality but is currently **100x–1000x** more expensive than WSOLA, making it unsuitable for lightweight CLI players like `cmus` without dedicated NPU/GPU acceleration.

---

## Conclusion
For a lightweight player, the optimal path remains a **Vectorized WSOLA with Hann Windowing**. It strikes the best balance between maintaining the "vim-like" speed of the application and providing clear, intelligible audio at variable tempos.

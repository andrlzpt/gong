import { AudioService } from '../bindings/changeme';
import { Events } from '@wailsio/runtime';

// Diagnostic controls are opt-in and never shown in production builds.
const audioTests = document.getElementById('audio-tests') as HTMLDetailsElement;
audioTests.hidden = !(
    import.meta.env.MODE === 'development' &&
    import.meta.env.VITE_AUDIO_TESTS === 'true'
);

const microphoneButton = document.getElementById(
    'test-microphone'
) as HTMLButtonElement;

const microphoneStatus = document.getElementById(
    'microphone-status'
) as HTMLParagraphElement;

function requestMicrophonePermission(): Promise<boolean> {
    const bridge = (window as Window & {
        wails?: {
            requestMicrophonePermission?: () => void;
        };
    }).wails;

    if (typeof bridge?.requestMicrophonePermission !== 'function') {
        return Promise.reject(
            new Error('Android microphone permission bridge is unavailable.')
        );
    }

    return new Promise((resolve, reject) => {
        const unsubscribe = Events.On(
            'gong:microphone-permission',
            (event) => {
                unsubscribe();
                resolve(event.data?.granted === true);
            }
        );

        try {
            bridge.requestMicrophonePermission!();
        } catch (error) {
            unsubscribe();
            reject(error);
        }
    });
}

microphoneButton.addEventListener('click', async () => {
    microphoneButton.disabled = true;
    microphoneStatus.textContent = 'Requesting access…';

    try {
        const stream = await navigator.mediaDevices.getUserMedia({
            audio: true,
        });

        stream.getTracks().forEach((track) => track.stop());
        microphoneStatus.textContent = 'Access granted. Microphone released.';
    } catch (error) {
        microphoneStatus.textContent =
            error instanceof DOMException && error.name === 'NotAllowedError'
                ? 'Microphone access denied.'
                : 'Could not access the microphone. Check the console.';

        if (error instanceof Error) {
            console.error(`Microphone: ${error.name}: ${error.message}`);
        } else {
            console.error(`Microphone: ${String(error)}`);
        }
    } finally {
        microphoneButton.disabled = false;
    }
});

const startOutputButton = document.getElementById(
    'start-output'
) as HTMLButtonElement;

const stopOutputButton = document.getElementById(
    'stop-output'
) as HTMLButtonElement;

const outputStatus = document.getElementById(
    'output-status'
) as HTMLParagraphElement;

startOutputButton.addEventListener('click', async () => {
    startOutputButton.disabled = true;
    outputStatus.textContent = 'Starting output…';

    try {
        await AudioService.StartOutput();
        outputStatus.textContent = 'Test tone running.';
        stopOutputButton.disabled = false;
    } catch (error) {
        outputStatus.textContent = 'Could not start output. Check the logs.';
        startOutputButton.disabled = false;
        stopOutputButton.disabled = false;
        console.error('Start output:', error);
    }
});

async function stopOutput(): Promise<boolean> {
    playbackGeneration++;
    const stoppingPreview = playbackState !== 'idle';
    if (stoppingPreview) {
        playbackState = 'stopping';
        refreshPreviewControls();
    }
    startOutputButton.disabled = true;
    stopOutputButton.disabled = true;
    outputStatus.textContent = 'Stopping output…';

    try {
        await AudioService.StopOutput();
        playbackState = 'idle';
        refreshPreviewControls();
        if (stoppingPreview && takeAvailable) {
            engineStatus.textContent = 'Take ready. Listen again, or stop here.';
        }
        outputStatus.textContent = 'Output stopped.';
        startOutputButton.disabled = false;
        return true;
    } catch (error) {
        if (stoppingPreview) {
            playbackState = 'recovery';
            refreshPreviewControls();
            engineStatus.textContent = 'Could not stop preview. Tap Stop to retry.';
        }
        outputStatus.textContent = 'Could not stop output. Try again.';
        stopOutputButton.disabled = false;
        console.error('Stop output:', error);
        return false;
    }
};

stopOutputButton.addEventListener('click', stopOutput);

document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible') {
        void stopOutput();
        if (!inputStartPending) {
            void stopInput();
        }
    }
});

const startInputButton = document.getElementById('start-input') as HTMLButtonElement;
const stopInputButton = document.getElementById('stop-input') as HTMLButtonElement;
const inputStatus = document.getElementById('input-status') as HTMLParagraphElement;
const inputMeterState = document.getElementById('input-meter-state') as HTMLSpanElement;
const inputMeterStatus = document.getElementById('input-meter-status') as HTMLParagraphElement;

let inputStartPending = false;

const recordButton = document.getElementById('record') as HTMLButtonElement;
const recordAction = recordButton.querySelector('.record-action') as HTMLSpanElement;
const recordTime = recordButton.querySelector('.time') as HTMLSpanElement;
const appStatus = document.querySelector('.header .status') as HTMLSpanElement;
const engineStatus = document.getElementById('engine-status') as HTMLParagraphElement;
const listenButton = document.getElementById('listen') as HTMLButtonElement;

let takeAvailable = false;
let playbackState: 'idle' | 'starting' | 'playing' | 'stopping' | 'recovery' = 'idle';
let playbackGeneration = 0;

type CaptureState = 'ready' | 'requesting' | 'recording' | 'stopping' | 'stopped' | 'recovery';
let captureState: CaptureState = 'ready';

function showCaptureState(state: CaptureState, message: string) {
    captureState = state;
    const canStop = state === 'recording' || state === 'recovery';
    recordButton.disabled = state === 'requesting' || state === 'stopping' || state === 'stopped';
    recordButton.dataset.action = canStop ? 'stop' : 'record';
    recordButton.setAttribute('aria-pressed', String(state === 'recording'));
    recordButton.setAttribute('aria-label', canStop ? 'Stop recording' : 'Record first take');
    recordAction.textContent = canStop ? 'STOP' : 'RECORD';
    // Duration will come from native recorded-frame counts, not a UI clock.
    recordTime.textContent = state === 'ready' ? '00:00' : '—:—';
    appStatus.dataset.state = state;
    appStatus.textContent = {
        ready: 'READY', requesting: 'MIC ACCESS', recording: 'REC',
        stopping: 'STOPPING', stopped: 'TAKE RECORDED', recovery: 'CHECK AUDIO'
    }[state];
    engineStatus.textContent = message;
    refreshPreviewControls();
}

function refreshPreviewControls() {
    const busy = playbackState === 'starting' || playbackState === 'stopping';
    const canStop = playbackState === 'playing' || playbackState === 'recovery';
    const canListen = captureState === 'stopped' && takeAvailable;
    listenButton.disabled = busy || (!canStop && !canListen);
    listenButton.textContent = canStop ? '■ Stop preview' : '▷ Listen';
    listenButton.setAttribute('aria-label', canStop ? 'Stop take preview' : 'Listen to recorded take');
    listenButton.setAttribute('aria-pressed', String(playbackState === 'playing'));

    if (captureState === 'stopped') {
        appStatus.dataset.state = canStop ? 'preview' : 'stopped';
        appStatus.textContent = busy ? 'PLEASE WAIT' : canStop ? 'PREVIEW' : 'TAKE READY';
    }
}

async function toggleTakePreview() {
    if (playbackState === 'starting' || playbackState === 'stopping') {
        return;
    }
    if (playbackState !== 'idle') {
        await stopOutput();
        return;
    }
    if (!takeAvailable || captureState !== 'stopped') {
        return;
    }

    const generation = ++playbackGeneration;
    playbackState = 'starting';
    refreshPreviewControls();
    engineStatus.textContent = 'Opening take preview…';

    try {
        await AudioService.PlayTake();
        if (generation !== playbackGeneration || document.visibilityState !== 'visible') {
            await stopOutput();
            return;
        }
        playbackState = 'playing';
        refreshPreviewControls();
        engineStatus.textContent = 'Preview plays once. Tap Stop to close preview before listening again.';
    } catch (error) {
        if (generation !== playbackGeneration) {
            return;
        }
        playbackState = 'recovery';
        refreshPreviewControls();
        engineStatus.textContent = 'Could not play take. Tap Stop to reset the output and try again.';
        console.error('Play take:', error);
    }
}

listenButton.addEventListener('click', toggleTakePreview);

recordButton.addEventListener('click', async () => {
    if (captureState === 'recording' || captureState === 'recovery') {
        await stopInput();
    } else if (captureState === 'ready') {
        await startInput();
    }
});

const meter = document.querySelector('.input-meter') as HTMLElement;
const meterFill = document.getElementById('input-meter-fill') as unknown as SVGPathElement;
const meterValue = document.getElementById('input-meter-value') as HTMLOutputElement;
const meterClip = document.getElementById('input-meter-clip') as HTMLSpanElement;

let meterGeneration = 0;
let meterTimer: ReturnType<typeof setTimeout> | undefined;

function clearMeterDisplay() {
    meter.dataset.state = 'inactive';
    meterFill.style.strokeDashoffset = '100';
    meterValue.textContent = '— dBFS';
    meterClip.hidden = true;
}

function stopMeter() {
    meterGeneration++;
    clearTimeout(meterTimer);
    clearMeterDisplay();
}

function startMeter() {
    stopMeter();
    const generation = meterGeneration;

    async function update() {
        try {
            const peak = await AudioService.ReadInputPeak();

            if (generation !== meterGeneration) {
                return;
            }

            if (!Number.isFinite(peak) || peak < 0) {
                throw new Error('Invalid microphone peak.');
            }

            const db = 20 * Math.log10(Math.max(peak, 0.000001));
            const displayDb = Math.max(-60, Math.min(0, db));
            const percent = ((displayDb + 60) / 60) * 100;

            meterFill.style.strokeDashoffset = String(100 - percent);
            meterValue.textContent = db < -60 ? '< −60 dBFS' : `${db.toFixed(1)} dBFS`;

            const clipped = peak >= 1;
            meter.dataset.state =
                clipped ? 'clip' : db>= -6 ? 'peak' : 'active';
            meterClip.hidden = !clipped;

            inputMeterState.textContent =
                clipped ? 'CLIP' : db >= -6 ? 'PEAK' : 'LISTENING';
            inputMeterStatus.textContent = 'Native microphone input · peak level';
        } catch (error) {
            if (generation !== meterGeneration) {
                return;
            }

            clearMeterDisplay();
            inputMeterState.textContent = 'NO READING';
            inputMeterStatus.textContent = 'Waiting for a native microphone reading.';
        }

        if (generation === meterGeneration) {
            meterTimer = setTimeout(update, 50);
        }
    }

    void update();
}

async function startInput() {
    if (inputStartPending) {
        return;
    }

    if (playbackState !== 'idle') {
        const stopped = await stopOutput();
        if (!stopped) {
            return;
        }
    }

    inputStartPending = true;
    showCaptureState('requesting', 'Requesting microphone permission…');
    startInputButton.disabled = true;
    microphoneButton.disabled = true;
    inputStatus.textContent = 'Starting native microphone…';

    try {
        inputStatus.textContent = 'Requesting microphone permission…';

        const granted = await requestMicrophonePermission();

        if (!granted) {
            showCaptureState('ready', 'Microphone permission denied. Tap Record to try again.');
            inputStatus.textContent = 'Microphone permission denied.';
            startInputButton.disabled = false;
            microphoneButton.disabled = false;
            return;
        }

        if (document.visibilityState !== 'visible') {
            throw new Error('Return to the app before starting microphone input.');
        }

        inputStatus.textContent = 'Starting native microphone…';

        await AudioService.StartInput();
        takeAvailable = false;
        if (document.visibilityState !== 'visible') {
            await stopInput();
            return;
        }
        showCaptureState('recording', 'Recording the first 3 seconds. Tap the square to stop.');
        inputStatus.textContent = 'Native microphone running.';
        startMeter();
        stopInputButton.disabled = false;
    } catch (error) {
        showCaptureState('recovery', 'Could not start recording. Tap Stop before trying again.');
        inputStatus.textContent = 'Could not start input. Check Android microphone permission and the logs.';
        startInputButton.disabled = false;
        stopInputButton.disabled = false;
        microphoneButton.disabled = false;
        console.error('Start input:', error);
    } finally {
        inputStartPending = false;
    }
}

startInputButton.addEventListener('click', startInput);

async function stopInput() {
    const wasCapturing = captureState === 'recording' || captureState === 'stopping';
    const wasStopped = captureState === 'stopped';
    showCaptureState('stopping', 'Stopping microphone…');
    stopMeter();
    startInputButton.disabled = true;
    stopInputButton.disabled = true;
    inputStatus.textContent = 'Stopping input…';

    try {
        await AudioService.StopInput();
        if (wasCapturing || wasStopped) {
            takeAvailable = true;
            showCaptureState('stopped', 'Take ready. Tap Listen to hear it.');
        } else {
            showCaptureState('ready', 'Tap the circle to record. First takes are currently limited to 3 seconds.');
        }
        inputStatus.textContent = 'Input stopped.';
        inputMeterState.textContent = 'INACTIVE';
        inputMeterStatus.textContent = 'Microphone idle.';
        startInputButton.disabled = false;
        microphoneButton.disabled = false;
    } catch (error) {
        showCaptureState('recovery', 'Could not stop recording. Tap Stop to retry.');
        inputStatus.textContent = 'Could not stop input. Try again.';
        stopInputButton.disabled = false;
        console.error('Stop input:', error);
    }
}

stopInputButton.addEventListener('click', stopInput);

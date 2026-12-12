#include <kinc/audio2/audio.h>
#include <kinc/audio2/default_device.c.h>

#include <kinc/backend/Android.h>
#include <kinc/log.h>

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>

#include <stdlib.h>
#include <string.h>

static kinc_a2_buffer_t a2_buffer;

static SLObjectItf engineObject;
static SLEngineItf engineEngine;
static SLObjectItf outputMixObject;
static SLObjectItf bqPlayerObject;
static SLPlayItf bqPlayerPlay = NULL;
static SLAndroidSimpleBufferQueueItf bqPlayerBufferQueue;

// The player runs at the device's native output rate, with buffers a whole
// number of native bursts long, in the low-latency performance mode. That is
// what Android's fast mixer path asks of a client; anything else
// ("AUDIO_OUTPUT_FLAG_FAST denied by server") goes through the normal mixer,
// which resamples and mixes our stream in audioserver at a real CPU cost.
#define DEFAULT_SAMPLE_RATE 48000
#define DEFAULT_BURST_FRAMES 240
// The smallest buffer we enqueue, in frames (~10 ms at 48 kHz): rounded up
// to a whole number of bursts. Every callback has a fixed cost in the
// mixer above us, so a lone 2-5 ms burst is not worth it.
#define MIN_BUFFER_FRAMES 480

static uint32_t sample_rate = DEFAULT_SAMPLE_RATE;
static int buffer_frames = MIN_BUFFER_FRAMES;
static int16_t *tempBuffer = NULL;

static void copySample(void *buffer) {
	float left_value = *(float *)&a2_buffer.channels[0][a2_buffer.read_location];
	float right_value = *(float *)&a2_buffer.channels[1][a2_buffer.read_location];
	a2_buffer.read_location += 1;
	if (a2_buffer.read_location >= a2_buffer.data_size) {
		a2_buffer.read_location = 0;
	}
	((int16_t *)buffer)[0] = (int16_t)(left_value * 32767);
	((int16_t *)buffer)[1] = (int16_t)(right_value * 32767);
}

static void bqPlayerCallback(SLAndroidSimpleBufferQueueItf caller, void *context) {
	if (kinc_a2_internal_callback(&a2_buffer, buffer_frames)) {
		for (int i = 0; i < buffer_frames * 2; i += 2) {
			copySample(&tempBuffer[i]);
		}
	}
	else {
		memset(tempBuffer, 0, buffer_frames * 2 * sizeof(int16_t));
	}
	SLresult result = (*bqPlayerBufferQueue)->Enqueue(bqPlayerBufferQueue, tempBuffer, buffer_frames * 2 * sizeof(int16_t));
}

// AudioManager.getProperty(name) as an int, or 0 when it is missing or not a
// number.
static int audio_manager_property(JNIEnv *env, jobject audioManager, jmethodID getProperty, const char *name) {
	jstring key = (*env)->NewStringUTF(env, name);
	jstring value = (jstring)(*env)->CallObjectMethod(env, audioManager, getProperty, key);
	(*env)->DeleteLocalRef(env, key);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		return 0;
	}
	if (value == NULL) {
		return 0;
	}
	const char *chars = (*env)->GetStringUTFChars(env, value, NULL);
	int result = chars != NULL ? atoi(chars) : 0;
	if (chars != NULL) {
		(*env)->ReleaseStringUTFChars(env, value, chars);
	}
	(*env)->DeleteLocalRef(env, value);
	return result;
}

// The output's native sample rate and burst size, from
// AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE / PROPERTY_OUTPUT_FRAMES_PER_BUFFER.
// Keeps the defaults when the query fails.
static void query_native_output(void) {
	ANativeActivity *activity = kinc_android_get_activity();
	if (activity == NULL || activity->vm == NULL || activity->clazz == NULL) {
		return;
	}
	JNIEnv *env;
	JavaVM *vm = activity->vm;
	(*vm)->AttachCurrentThread(vm, &env, NULL);

	int rate = 0;
	int burst = 0;
	jclass activityClass = (*env)->GetObjectClass(env, activity->clazz);
	jmethodID getSystemService = (*env)->GetMethodID(env, activityClass, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
	jstring audioName = (*env)->NewStringUTF(env, "audio");
	jobject audioManager = (*env)->CallObjectMethod(env, activity->clazz, getSystemService, audioName);
	(*env)->DeleteLocalRef(env, audioName);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		audioManager = NULL;
	}
	if (audioManager != NULL) {
		jclass audioManagerClass = (*env)->GetObjectClass(env, audioManager);
		jmethodID getProperty = (*env)->GetMethodID(env, audioManagerClass, "getProperty", "(Ljava/lang/String;)Ljava/lang/String;");
		if (getProperty != NULL) {
			rate = audio_manager_property(env, audioManager, getProperty, "android.media.property.OUTPUT_SAMPLE_RATE");
			burst = audio_manager_property(env, audioManager, getProperty, "android.media.property.OUTPUT_FRAMES_PER_BUFFER");
		}
		else if ((*env)->ExceptionCheck(env)) {
			(*env)->ExceptionClear(env);
		}
		(*env)->DeleteLocalRef(env, audioManagerClass);
		(*env)->DeleteLocalRef(env, audioManager);
	}
	(*env)->DeleteLocalRef(env, activityClass);
	(*vm)->DetachCurrentThread(vm);

	if (rate >= 8000 && rate <= 192000) {
		sample_rate = (uint32_t)rate;
	}
	if (burst <= 0 || burst > 8192) {
		burst = DEFAULT_BURST_FRAMES;
	}
	buffer_frames = burst * ((MIN_BUFFER_FRAMES + burst - 1) / burst);
	kinc_log(KINC_LOG_LEVEL_INFO, "Audio output: %d Hz native (reported %d), burst %d frames, buffer %d frames", (int)sample_rate, rate, burst,
	         buffer_frames);
}

static bool initialized = false;

void kinc_a2_init() {
	if (initialized) {
		return;
	}

	kinc_a2_internal_init();
	initialized = true;

	a2_buffer.read_location = 0;
	a2_buffer.write_location = 0;
	a2_buffer.data_size = 128 * 1024;
	a2_buffer.channel_count = 2;
	a2_buffer.channels[0] = (float *)malloc(a2_buffer.data_size * sizeof(float));
	a2_buffer.channels[1] = (float *)malloc(a2_buffer.data_size * sizeof(float));

	query_native_output();
	tempBuffer = (int16_t *)malloc(buffer_frames * 2 * sizeof(int16_t));

	SLresult result;
	result = slCreateEngine(&engineObject, 0, NULL, 0, NULL, NULL);
	result = (*engineObject)->Realize(engineObject, SL_BOOLEAN_FALSE);
	result = (*engineObject)->GetInterface(engineObject, SL_IID_ENGINE, &engineEngine);

	const SLInterfaceID ids[] = {SL_IID_VOLUME};
	const SLboolean req[] = {SL_BOOLEAN_FALSE};
	result = (*engineEngine)->CreateOutputMix(engineEngine, &outputMixObject, 1, ids, req);
	result = (*outputMixObject)->Realize(outputMixObject, SL_BOOLEAN_FALSE);

	SLDataLocator_AndroidSimpleBufferQueue loc_bufq = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2};
	// SLDataFormat_PCM's rate is in milliHertz.
	SLDataFormat_PCM format_pcm = {SL_DATAFORMAT_PCM,           2,
	                               sample_rate * 1000,          SL_PCMSAMPLEFORMAT_FIXED_16,
	                               SL_PCMSAMPLEFORMAT_FIXED_16, SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT,
	                               SL_BYTEORDER_LITTLEENDIAN};
	SLDataSource audioSrc = {&loc_bufq, &format_pcm};

	SLDataLocator_OutputMix loc_outmix = {SL_DATALOCATOR_OUTPUTMIX, outputMixObject};
	SLDataSink audioSnk = {&loc_outmix, NULL};

	const SLInterfaceID ids1[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE, SL_IID_ANDROIDCONFIGURATION};
	const SLboolean req1[] = {SL_BOOLEAN_TRUE, SL_BOOLEAN_FALSE};
	result = (*engineEngine)->CreateAudioPlayer(engineEngine, &(bqPlayerObject), &audioSrc, &audioSnk, 2, ids1, req1);

#ifdef SL_ANDROID_KEY_PERFORMANCE_MODE
	// Ask for the low-latency (fast) path; Android 7.1+ honors it, older
	// versions ignore it. Must be set before Realize.
	{
		SLAndroidConfigurationItf config;
		if ((*bqPlayerObject)->GetInterface(bqPlayerObject, SL_IID_ANDROIDCONFIGURATION, &config) == SL_RESULT_SUCCESS) {
			SLuint32 mode = SL_ANDROID_PERFORMANCE_LATENCY;
			(*config)->SetConfiguration(config, SL_ANDROID_KEY_PERFORMANCE_MODE, &mode, sizeof(SLuint32));
		}
	}
#endif

	result = (*bqPlayerObject)->Realize(bqPlayerObject, SL_BOOLEAN_FALSE);

	result = (*bqPlayerObject)->GetInterface(bqPlayerObject, SL_IID_PLAY, &(bqPlayerPlay));

	result = (*bqPlayerObject)->GetInterface(bqPlayerObject, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &(bqPlayerBufferQueue));

	result = (*bqPlayerBufferQueue)->RegisterCallback(bqPlayerBufferQueue, bqPlayerCallback, NULL);

	result = (*bqPlayerPlay)->SetPlayState(bqPlayerPlay, SL_PLAYSTATE_PLAYING);

	memset(tempBuffer, 0, buffer_frames * 2 * sizeof(int16_t));
	result = (*bqPlayerBufferQueue)->Enqueue(bqPlayerBufferQueue, tempBuffer, buffer_frames * 2 * sizeof(int16_t));
}

void pauseAudio() {
	if (bqPlayerPlay == NULL) {
		return;
	}
	SLresult result = (*bqPlayerPlay)->SetPlayState(bqPlayerPlay, SL_PLAYSTATE_PAUSED);
}

void resumeAudio() {
	if (bqPlayerPlay == NULL) {
		return;
	}
	SLresult result = (*bqPlayerPlay)->SetPlayState(bqPlayerPlay, SL_PLAYSTATE_PLAYING);
}

void kinc_a2_update() {}

void kinc_a2_shutdown() {
	if (bqPlayerObject != NULL) {
		(*bqPlayerObject)->Destroy(bqPlayerObject);
		bqPlayerObject = NULL;
		bqPlayerPlay = NULL;
		bqPlayerBufferQueue = NULL;
	}
	if (outputMixObject != NULL) {
		(*outputMixObject)->Destroy(outputMixObject);
		outputMixObject = NULL;
	}
	if (engineObject != NULL) {
		(*engineObject)->Destroy(engineObject);
		engineObject = NULL;
		engineEngine = NULL;
	}
}

uint32_t kinc_a2_samples_per_second(void) {
	return sample_rate;
}

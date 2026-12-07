/*
 * StreamSpook for OBS
 * Copyright (C) 2026 Fortyworks
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version. See LICENSE for details.
 */
/*
 * 同時配信の追加の送り先（Twitch に配信しながら YouTube にも送る、など）。
 *
 * ─── 何をするか ────────────────────────────────────────────────────────────
 * OBS 本体の配信の出力は 1 本だけで、送り先を増やせない。ここでは RTMP の出力を
 * もう 1 本作り、**メインの配信が使っているエンコーダーをそのまま付ける**。
 * エンコードは 1 回のままで、できたものを 2 か所へ送る（上りの帯域は 2 本ぶん要る）。
 * OBS 本体の詳細出力モードの録画が「配信のエンコーダーを使う」でやっているのと同じ
 * やり方で、公開 API（obs_output_set_video_encoder2 ほか）だけで組んでいる。
 *
 * ─── 話し方（obs-websocket の vendor API。vendor 名 "stream-spook"） ────────
 *   要求 relay_arm     { server, key, track? }
 *                      → { armed, active, reason? }
 *                      送り先を覚える。メインの配信が始まったら一緒に始め、止まったら
 *                      一緒に止める。すでに配信中ならその場で始める。止まっている送り先に
 *                      もう一度呼ぶと始め直す（失敗したあとのやり直し）。
 *                      track はメインの何番目の映像エンコーダーを使うか（拡張配信の段。
 *                      省くと 0）
 *   要求 relay_disarm  {} → {}。止めて、覚えた送り先を忘れる
 *   要求 relay_status  {} → { armed, main_active, active, reconnecting, bytes, frames,
 *                            dropped, congestion, code, error, reason, track, tracks[] }
 *
 * reason は始められなかった理由・止まった理由:
 *   not_streaming（メインが配信していない）/ no_track（その段が無い）/ no_audio /
 *   start_failed / main_stopped（メインと一緒に止めた）/ disarmed /
 *   bad_request（server が rtmp:// / rtmps:// でない・key が空・長すぎる）
 * code は送り先の出力が止まったときの OBS の終了コード（OBS_OUTPUT_*。0 = 正常）、
 * error は OBS が付けた文（無ければ空）。
 *
 * ─── 鍵は持ち続けない ──────────────────────────────────────────────────────
 * ストリームキーはメモリにだけ置き、ファイルにもログにも書かない。OBS を再起動したら
 * 忘れるので、アプリはつないだら relay_arm を呼び直す（アプリ側では OS の保管庫に置く）。
 *
 * ─── メインの出力の取り方 ──────────────────────────────────────────────────
 * obs-frontend-api の obs_frontend_get_streaming_output（拡張配信のときは multitrack の
 * 出力が返る）と、配信の開始 / 停止のイベント。**obs-frontend-api.dll から名前で引く。**
 * リンクすると、フロントエンドの無いところ（Streamlabs Desktop・smoke）でこの DLL ごと
 * 読み込めなくなる（フィルタも道連れになる）。引けなければ要求を足さない
 * （host_info の features.relay が false）。
 *
 * ─── 錠の順番 ──────────────────────────────────────────────────────────────
 * obs_output_start / obs_output_stop は、その場で "stop" のシグナルを出すことがある
 * （つなぐ前に止めた・始められなかった）。シグナルの受け手は R.mutex を取るので、
 * **R.mutex を持ったまま出力を始めない・止めない。** 参照を取ってから錠を外して呼ぶ。
 * 出力を返す（release）のも、"stop" の受け手を外してから錠の外で。
 */
#include "relay.h"

#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "host.h"
#include "plugin-support.h"
#include "vendor.h"

#define REQ_ARM "relay_arm"
#define REQ_DISARM "relay_disarm"
#define REQ_STATUS "relay_status"

#define OUTPUT_NAME "StreamSpook: simulcast"
#define SERVICE_NAME "StreamSpook: simulcast service"

#define FIELD_MAX 512
#define ERROR_MAX 256
/* メインが持てる映像エンコーダーの数（libobs の MAX_OUTPUT_VIDEO_ENCODERS） */
#define MAX_TRACKS 6
/* 止めたが、まだ送り終えていない出力。返すのは止まりきってから */
#define MAX_RETIRED 8
/* 見回りの間隔 */
#define SWEEP_MS 500
/* つなぎ直しの回数と間（OBS の配信の既定と同じ） */
#define RECONNECT_RETRIES 25
#define RECONNECT_DELAY_SEC 2

/* ─── obs-frontend-api（名前で引く） ──────────────────────────────────────── */

/* obs-frontend-api.h の enum obs_frontend_event の値。ABI なので変わらない */
enum {
	FE_STREAMING_STARTED = 1,
	FE_STREAMING_STOPPING = 2,
	FE_STREAMING_STOPPED = 3,
	FE_EXIT = 17,
};

typedef void (*fe_event_cb)(int event, void *priv);

static struct {
	obs_output_t *(*get_streaming_output)(void);
	void (*add_event_callback)(fe_event_cb cb, void *priv);
	void (*remove_event_callback)(fe_event_cb cb, void *priv);
	bool ready;
} F;

static void frontend_api_load(void)
{
	memset(&F, 0, sizeof(F));
#ifdef _WIN32
	HMODULE fe = GetModuleHandleW(L"obs-frontend-api.dll");
	if (!fe)
		return;
	F.get_streaming_output = (obs_output_t * (*)(void)) GetProcAddress(fe, "obs_frontend_get_streaming_output");
	F.add_event_callback = (void (*)(fe_event_cb, void *))GetProcAddress(fe, "obs_frontend_add_event_callback");
	F.remove_event_callback =
		(void (*)(fe_event_cb, void *))GetProcAddress(fe, "obs_frontend_remove_event_callback");
#endif
	F.ready = F.get_streaming_output && F.add_event_callback && F.remove_event_callback;
}

/* ─── 状態 ────────────────────────────────────────────────────────────────── */

struct retired {
	obs_output_t *output;
	obs_service_t *service;
};

static struct {
	bool enabled;
	bool callback_added;

	pthread_mutex_t mutex;

	/* 覚えた送り先。R.mutex の下で */
	bool armed;
	char server[FIELD_MAX];
	char key[FIELD_MAX];
	int track;
	bool exiting; /* OBS が終わるところ。もう始めない */

	/* いまの送り先の出力（強い参照）。止まっても次に始めるまで残す（状態を読むため） */
	obs_output_t *output;
	obs_service_t *service;
	int output_track;

	/* 止まった理由。R.mutex の下で */
	long long code;
	char error[ERROR_MAX];
	const char *reason; /* 静的な文字列。無ければ NULL */

	struct retired retired[MAX_RETIRED];
	size_t retired_count;

	pthread_t thread;
	bool thread_started;
	volatile bool stopping;
	os_event_t *wake;
} R;

static void wipe_key(void)
{
	/* 鍵を置いていたところを 0 で埋める（忘れるときに残さない） */
	volatile char *p = R.key;
	for (size_t i = 0; i < sizeof(R.key); i++)
		p[i] = 0;
}

/* メインの配信の出力（強い参照）。無ければ NULL */
static obs_output_t *main_output(void)
{
	return F.ready ? F.get_streaming_output() : NULL;
}

static bool main_active(void)
{
	obs_output_t *main = main_output();
	const bool active = main && obs_output_active(main);
	obs_output_release(main);
	return active;
}

static const char *code_reason(long long code)
{
	switch (code) {
	case OBS_OUTPUT_SUCCESS:
		return NULL;
	case OBS_OUTPUT_BAD_PATH:
		return "bad_path";
	case OBS_OUTPUT_CONNECT_FAILED:
		return "connect_failed";
	case OBS_OUTPUT_INVALID_STREAM:
		return "invalid_stream";
	case OBS_OUTPUT_DISCONNECTED:
		return "disconnected";
	case OBS_OUTPUT_UNSUPPORTED:
		return "unsupported";
	case OBS_OUTPUT_NO_SPACE:
		return "no_space";
	case OBS_OUTPUT_ENCODE_ERROR:
		return "encode_error";
	default:
		return "error";
	}
}

/* 送り先の出力が止まった（OBS の出力のスレッドから） */
static void on_output_stop(void *priv, calldata_t *cd)
{
	UNUSED_PARAMETER(priv);
	obs_output_t *output = calldata_ptr(cd, "output");
	const long long code = calldata_int(cd, "code");
	const char *msg = output ? obs_output_get_last_error(output) : NULL;

	pthread_mutex_lock(&R.mutex);
	if (output && output == R.output) {
		R.code = code;
		if (code != OBS_OUTPUT_SUCCESS) {
			R.reason = code_reason(code);
			snprintf(R.error, sizeof(R.error), "%s", msg ? msg : "");
		}
	}
	pthread_mutex_unlock(&R.mutex);
	if (code != OBS_OUTPUT_SUCCESS)
		obs_log(LOG_WARNING, "simulcast output stopped (code %lld)", code);
	else
		obs_log(LOG_INFO, "simulcast output stopped");
}

static void release_pair(obs_output_t *output, obs_service_t *service)
{
	if (output) {
		signal_handler_disconnect(obs_output_get_signal_handler(output), "stop", on_output_stop, NULL);
		obs_output_release(output);
	}
	obs_service_release(service);
}

/* いまの出力を「返す待ち」へ回す。R.mutex の下で。あふれたら呼んだ側が返す */
static bool retire_current_locked(struct retired *overflow)
{
	overflow->output = NULL;
	overflow->service = NULL;
	if (!R.output && !R.service)
		return true;
	if (R.retired_count < MAX_RETIRED) {
		R.retired[R.retired_count].output = R.output;
		R.retired[R.retired_count].service = R.service;
		R.retired_count++;
	} else {
		overflow->output = R.output;
		overflow->service = R.service;
	}
	R.output = NULL;
	R.service = NULL;
	return overflow->output == NULL;
}

/* いまの出力を止める。reason は止めた理由（静的な文字列） */
static void stop_current(const char *reason)
{
	pthread_mutex_lock(&R.mutex);
	obs_output_t *output = R.output ? obs_output_get_ref(R.output) : NULL;
	if (output && obs_output_active(output))
		R.reason = reason;
	pthread_mutex_unlock(&R.mutex);
	if (!output)
		return;
	if (obs_output_active(output))
		obs_output_stop(output);
	obs_output_release(output);
}

/* いまの出力を止めて「返す待ち」へ回す（送り先を差し替える前に）。止まりきるのを待たない */
static void stop_and_retire(const char *reason)
{
	stop_current(reason);
	struct retired overflow;
	pthread_mutex_lock(&R.mutex);
	retire_current_locked(&overflow);
	pthread_mutex_unlock(&R.mutex);
	if (overflow.output && obs_output_active(overflow.output))
		obs_output_force_stop(overflow.output);
	release_pair(overflow.output, overflow.service);
}

static bool current_active(void)
{
	pthread_mutex_lock(&R.mutex);
	const bool active = R.output && obs_output_active(R.output);
	pthread_mutex_unlock(&R.mutex);
	return active;
}

static void set_failure(const char *reason, const char *error)
{
	pthread_mutex_lock(&R.mutex);
	R.reason = reason;
	R.code = 0;
	snprintf(R.error, sizeof(R.error), "%s", error ? error : "");
	pthread_mutex_unlock(&R.mutex);
}

/* 覚えた送り先へ始める。始めたら true。始められなければ理由を R.reason に残す */
static bool try_start(void)
{
	char server[FIELD_MAX];
	char key[FIELD_MAX];
	int track;

	pthread_mutex_lock(&R.mutex);
	if (!R.armed || R.exiting || (R.output && obs_output_active(R.output))) {
		pthread_mutex_unlock(&R.mutex);
		return false;
	}
	memcpy(server, R.server, sizeof(server));
	memcpy(key, R.key, sizeof(key));
	track = R.track;
	pthread_mutex_unlock(&R.mutex);

	bool started = false;
	obs_output_t *main = main_output();
	obs_encoder_t *venc = NULL;
	obs_encoder_t *aenc = NULL;
	if (!main || !obs_output_active(main)) {
		set_failure("not_streaming", NULL);
		goto done;
	}
	venc = obs_output_get_video_encoder2(main, (size_t)track);
	aenc = obs_output_get_audio_encoder(main, 0);
	if (!venc) {
		set_failure("no_track", NULL);
		goto done;
	}
	if (!aenc) {
		set_failure("no_audio", NULL);
		goto done;
	}

	obs_data_t *svc_settings = obs_data_create();
	obs_data_set_string(svc_settings, "server", server);
	obs_data_set_string(svc_settings, "key", key);
	obs_data_set_bool(svc_settings, "use_auth", false);
	obs_service_t *service = obs_service_create_private("rtmp_custom", SERVICE_NAME, svc_settings);
	obs_data_release(svc_settings);

	obs_output_t *output = service ? obs_output_create("rtmp_output", OUTPUT_NAME, NULL, NULL) : NULL;
	if (!service || !output) {
		obs_output_release(output);
		obs_service_release(service);
		set_failure("start_failed", NULL);
		goto done;
	}
	obs_output_set_video_encoder(output, venc);
	obs_output_set_audio_encoder(output, aenc, 0);
	obs_output_set_service(output, service);
	obs_output_set_reconnect_settings(output, RECONNECT_RETRIES, RECONNECT_DELAY_SEC);
	signal_handler_connect(obs_output_get_signal_handler(output), "stop", on_output_stop, NULL);

	struct retired overflow;
	pthread_mutex_lock(&R.mutex);
	retire_current_locked(&overflow);
	R.output = output;
	R.service = service;
	R.output_track = track;
	R.code = 0;
	R.error[0] = '\0';
	R.reason = NULL;
	pthread_mutex_unlock(&R.mutex);
	release_pair(overflow.output, overflow.service);

	/* 錠の外で（始められないとき、その場で "stop" が来る） */
	started = obs_output_start(output);
	if (started) {
		obs_log(LOG_INFO, "simulcast output started (track %d)", track);
	} else {
		const char *msg = obs_output_get_last_error(output);
		pthread_mutex_lock(&R.mutex);
		if (R.output == output) {
			if (!R.reason)
				R.reason = "start_failed";
			if (!R.error[0])
				snprintf(R.error, sizeof(R.error), "%s", msg ? msg : "");
		}
		pthread_mutex_unlock(&R.mutex);
		obs_log(LOG_WARNING, "simulcast output failed to start");
	}

done:
	obs_output_release(main);
	/* 写した鍵をスタックに残さない */
	volatile char *p = key;
	for (size_t i = 0; i < sizeof(key); i++)
		p[i] = 0;
	return started;
}

/* ─── 配信の開始 / 停止に付いていく ───────────────────────────────────────── */

static void release_all(void)
{
	struct retired dead[MAX_RETIRED + 1];
	size_t n = 0;
	pthread_mutex_lock(&R.mutex);
	for (size_t i = 0; i < R.retired_count; i++)
		dead[n++] = R.retired[i];
	R.retired_count = 0;
	if (R.output || R.service) {
		dead[n].output = R.output;
		dead[n].service = R.service;
		n++;
		R.output = NULL;
		R.service = NULL;
	}
	pthread_mutex_unlock(&R.mutex);
	for (size_t i = 0; i < n; i++) {
		if (dead[i].output && obs_output_active(dead[i].output))
			obs_output_force_stop(dead[i].output);
		release_pair(dead[i].output, dead[i].service);
	}
}

static void on_frontend_event(int event, void *priv)
{
	UNUSED_PARAMETER(priv);
	switch (event) {
	case FE_STREAMING_STARTED:
		try_start();
		break;
	case FE_STREAMING_STOPPING:
	case FE_STREAMING_STOPPED:
		stop_current("main_stopped");
		break;
	case FE_EXIT:
		/* 出力は OBS が畳む前に返す（残すと終わるときに漏れとして数えられる） */
		pthread_mutex_lock(&R.mutex);
		R.exiting = true;
		R.armed = false;
		wipe_key();
		pthread_mutex_unlock(&R.mutex);
		stop_current("main_stopped");
		release_all();
		break;
	default:
		break;
	}
}

/* 止まりきった出力を返す。メインが止まっているのに送り続けていたら止める（取りこぼしの保険） */
static void sweep(void)
{
	struct retired dead[MAX_RETIRED];
	size_t n = 0;
	pthread_mutex_lock(&R.mutex);
	for (size_t i = 0; i < R.retired_count;) {
		if (!obs_output_active(R.retired[i].output)) {
			dead[n++] = R.retired[i];
			R.retired[i] = R.retired[R.retired_count - 1];
			R.retired_count--;
			continue;
		}
		i++;
	}
	pthread_mutex_unlock(&R.mutex);
	for (size_t i = 0; i < n; i++)
		release_pair(dead[i].output, dead[i].service);

	if (current_active() && !main_active())
		stop_current("main_stopped");
}

static void *thread_main(void *unused)
{
	UNUSED_PARAMETER(unused);
	os_set_thread_name("stream-spook-relay");
	while (!os_atomic_load_bool(&R.stopping)) {
		os_event_timedwait(R.wake, SWEEP_MS);
		if (os_atomic_load_bool(&R.stopping))
			break;
		sweep();
	}
	return NULL;
}

/* ─── vendor の要求 ───────────────────────────────────────────────────────── */

static bool has_rtmp_scheme(const char *server)
{
	return strncmp(server, "rtmp://", 7) == 0 || strncmp(server, "rtmps://", 8) == 0;
}

static void reply_reason(obs_data_t *res)
{
	pthread_mutex_lock(&R.mutex);
	const char *reason = R.reason;
	pthread_mutex_unlock(&R.mutex);
	if (reason)
		obs_data_set_string(res, "reason", reason);
}

static void req_arm(obs_data_t *req, obs_data_t *res, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *server = req ? obs_data_get_string(req, "server") : "";
	const char *key = req ? obs_data_get_string(req, "key") : "";
	long long track = req && obs_data_has_user_value(req, "track") ? obs_data_get_int(req, "track") : 0;
	if (!server || !key || !has_rtmp_scheme(server) || !key[0] || strlen(server) >= FIELD_MAX ||
	    strlen(key) >= FIELD_MAX || track < 0 || track >= MAX_TRACKS) {
		obs_data_set_bool(res, "armed", false);
		obs_data_set_bool(res, "active", current_active());
		obs_data_set_string(res, "reason", "bad_request");
		return;
	}

	pthread_mutex_lock(&R.mutex);
	const bool changed = !R.armed || strcmp(R.server, server) != 0 || strcmp(R.key, key) != 0 ||
			     R.track != (int)track;
	if (!R.exiting) {
		R.armed = true;
		snprintf(R.server, sizeof(R.server), "%s", server);
		snprintf(R.key, sizeof(R.key), "%s", key);
		R.track = (int)track;
	}
	const bool armed = R.armed;
	pthread_mutex_unlock(&R.mutex);

	/* 送り先が変わったら、いまの 1 本を止めてから新しいほうで始める。
	 * 止めた出力は送り終えるまで active のままなので、返す待ちへ回してから始める */
	if (changed && current_active())
		stop_and_retire("disarmed");
	if (armed && !current_active() && main_active())
		try_start();

	obs_data_set_bool(res, "armed", armed);
	obs_data_set_bool(res, "active", current_active());
	reply_reason(res);
}

static void req_disarm(obs_data_t *req, obs_data_t *res, void *priv)
{
	UNUSED_PARAMETER(req);
	UNUSED_PARAMETER(res);
	UNUSED_PARAMETER(priv);
	pthread_mutex_lock(&R.mutex);
	R.armed = false;
	R.server[0] = '\0';
	wipe_key();
	pthread_mutex_unlock(&R.mutex);
	stop_current("disarmed");
}

static void add_tracks(obs_data_t *res, obs_output_t *main)
{
	obs_data_array_t *tracks = obs_data_array_create();
	for (size_t i = 0; main && i < MAX_TRACKS; i++) {
		obs_encoder_t *venc = obs_output_get_video_encoder2(main, i);
		if (!venc)
			continue;
		obs_data_t *t = obs_data_create();
		obs_data_set_int(t, "index", (long long)i);
		obs_data_set_int(t, "width", obs_encoder_get_width(venc));
		obs_data_set_int(t, "height", obs_encoder_get_height(venc));
		const char *codec = obs_encoder_get_codec(venc);
		obs_data_set_string(t, "codec", codec ? codec : "");
		obs_data_t *settings = obs_encoder_get_settings(venc);
		obs_data_set_int(t, "bitrate", settings ? obs_data_get_int(settings, "bitrate") : 0);
		obs_data_release(settings);
		obs_data_array_push_back(tracks, t);
		obs_data_release(t);
	}
	obs_data_set_array(res, "tracks", tracks);
	obs_data_array_release(tracks);
}

static void req_status(obs_data_t *req, obs_data_t *res, void *priv)
{
	UNUSED_PARAMETER(req);
	UNUSED_PARAMETER(priv);
	obs_output_t *main = main_output();
	const bool main_on = main && obs_output_active(main);
	obs_data_set_bool(res, "main_active", main_on);
	add_tracks(res, main_on ? main : NULL);
	obs_output_release(main);

	pthread_mutex_lock(&R.mutex);
	obs_output_t *out = R.output;
	const bool active = out && obs_output_active(out);
	obs_data_set_bool(res, "armed", R.armed);
	obs_data_set_bool(res, "active", active);
	obs_data_set_bool(res, "reconnecting", active && obs_output_reconnecting(out));
	obs_data_set_int(res, "bytes", out ? (long long)obs_output_get_total_bytes(out) : 0);
	obs_data_set_int(res, "frames", out ? obs_output_get_total_frames(out) : 0);
	obs_data_set_int(res, "dropped", out ? obs_output_get_frames_dropped(out) : 0);
	obs_data_set_double(res, "congestion", active ? obs_output_get_congestion(out) : 0.0);
	obs_data_set_int(res, "code", R.code);
	obs_data_set_string(res, "error", R.error);
	if (R.reason)
		obs_data_set_string(res, "reason", R.reason);
	obs_data_set_int(res, "track", out ? R.output_track : R.track);
	pthread_mutex_unlock(&R.mutex);
}

/* ─── 立ち上げ・片付け ────────────────────────────────────────────────────── */

void relay_init(void)
{
	memset(&R, 0, sizeof(R));
	pthread_mutex_init(&R.mutex, NULL);

	if (!ss_vendor_available()) {
		obs_log(LOG_INFO, "simulcast is disabled (no way to talk to the app)");
		return;
	}
	if (ss_host() == SS_HOST_STREAMLABS) {
		obs_log(LOG_INFO, "simulcast is disabled on Streamlabs Desktop");
		return;
	}
	frontend_api_load();
	if (!F.ready) {
		obs_log(LOG_INFO, "simulcast is disabled (obs-frontend-api not found)");
		return;
	}
	if (os_event_init(&R.wake, OS_EVENT_TYPE_AUTO) != 0) {
		obs_log(LOG_WARNING, "simulcast: failed to create wake event");
		return;
	}
	if (pthread_create(&R.thread, NULL, thread_main, NULL) != 0) {
		obs_log(LOG_WARNING, "simulcast: failed to start thread");
		os_event_destroy(R.wake);
		R.wake = NULL;
		return;
	}
	R.thread_started = true;

	F.add_event_callback(on_frontend_event, NULL);
	R.callback_added = true;
	ss_vendor_register_request(REQ_ARM, req_arm, NULL);
	ss_vendor_register_request(REQ_DISARM, req_disarm, NULL);
	ss_vendor_register_request(REQ_STATUS, req_status, NULL);
	R.enabled = true;
	obs_log(LOG_INFO, "simulcast ready");
}

void relay_shutdown(void)
{
	/* フロントエンドのコールバックは、OBS がフロントエンドを畳んだあとに外すと
	 * 何もしない（壊れもしない）。出力は EXIT のイベントで返し終えている */
	if (R.callback_added) {
		F.remove_event_callback(on_frontend_event, NULL);
		R.callback_added = false;
	}
	if (R.thread_started) {
		os_atomic_set_bool(&R.stopping, true);
		os_event_signal(R.wake);
		pthread_join(R.thread, NULL);
		R.thread_started = false;
	}
	if (R.wake) {
		os_event_destroy(R.wake);
		R.wake = NULL;
	}
	release_all();
	wipe_key();
	pthread_mutex_destroy(&R.mutex);
	R.enabled = false;
}

bool relay_available(void)
{
	return R.enabled;
}

/***************************************************************************
 *                                  _   _ ____  _
 *  Project                     ___| | | |  _ \| |
 *                             / __| | | | |_) | |
 *                            | (__| |_| |  _ <| |___
 *                             \___|\___/|_| \_\_____|
 *
 * Copyright (C) Daniel Stenberg, <daniel@haxx.se>, et al.
 *
 * This software is licensed as described in the file COPYING, which
 * you should have received as part of this distribution. The terms
 * are also available at https://curl.se/docs/copyright.html.
 *
 * You may opt to use, copy, modify, merge, publish, distribute and/or sell
 * copies of the Software, and permit persons to whom the Software is
 * furnished to do so, under the terms of the COPYING file.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 * SPDX-License-Identifier: curl
 *
 ***************************************************************************/
#include "unitcheck.h"

#include "urldata.h"
#include "cfilters.h"
#include "curl_trc.h"
#include "ftp.h"
#include "ftp-int.h"
#include "select.h"

/* Test the gating in Curl_conn_adjust_pollset(): each filter chain
 * of a connection must only get to adjust the pollset when the transfer
 * wants to send or receive, or when that chain itself is connecting or
 * shutting down. One chain being in connect or shutdown must not add
 * poll events for the other, see #21671. */

struct t2606_ctx {
  int calls;
  bool add_socket;
  curl_socket_t sock;
};

static void t2606_cf_destroy(struct Curl_cfilter *cf,
                             struct Curl_easy *data)
{
  (void)data;
  /* ctx is owned by the test case, nothing to free */
  cf->ctx = NULL;
}

static CURLcode t2606_cf_connect(struct Curl_cfilter *cf,
                                 struct Curl_easy *data,
                                 bool *done)
{
  (void)cf;
  (void)data;
  *done = TRUE;
  return CURLE_OK;
}

static CURLcode t2606_cf_adjust_pollset(struct Curl_cfilter *cf,
                                        struct Curl_easy *data,
                                        struct easy_pollset *ps)
{
  struct t2606_ctx *ctx = cf->ctx;
  ctx->calls++;
  if(ctx->add_socket)
    return Curl_pollset_add_in(data, ps, ctx->sock);
  return CURLE_OK;
}

static const struct Curl_cftype t2606_cft = {
  "TEST-PS",
  CF_TYPE_IP_CONNECT,
  CURL_LOG_LVL_NONE,
  t2606_cf_destroy,
  t2606_cf_connect,
  Curl_cf_def_shutdown,
  t2606_cf_adjust_pollset,
  Curl_cf_def_data_pending,
  Curl_cf_def_send,
  Curl_cf_def_recv,
  Curl_cf_def_cntrl,
  Curl_cf_def_conn_is_alive,
  Curl_cf_def_conn_keep_alive,
  Curl_cf_def_query,
};

struct t2606_case {
  int id;
  bool c0_connected;
  bool c0_shutdown;   /* shutdown started on the chain */
  bool xfer_io;       /* the pollset holds a transfer socket already */
  bool c0_adds;       /* chain 0 adds a socket when called */
  int exp_c0_calls;
};

static CURLcode t2606_setup(CURL **easy)
{
  CURLcode result = CURLE_OK;

  global_init(CURL_GLOBAL_ALL);
  *easy = curl_easy_init();
  if(!*easy) {
    curl_global_cleanup();
    return CURLE_OUT_OF_MEMORY;
  }
  return result;
}

static void t2606_stop(CURL *easy)
{
  curl_easy_cleanup(easy);
  curl_global_cleanup();
}

static void t2606_run(struct Curl_easy *data, const struct t2606_case *tc)
{
  struct connectdata *conn;
  struct Curl_cfilter *cf0 = NULL;
  struct t2606_ctx ctx0;
  struct easy_pollset ps;
  CURLcode result;
  char msg[128];

  conn = curlx_calloc(1, sizeof(*conn));
  abort_if(!conn, "could not allocate a connection");

  conn->created = curlx_now();
  Curl_cfchain_init(&conn->chain, conn, TRUE);

  memset(&ctx0, 0, sizeof(ctx0));
  ctx0.sock = 42;
  ctx0.add_socket = tc->c0_adds;

  result = Curl_cf_create(&cf0, &t2606_cft, &ctx0);
  fail_unless(!result, "creating filter chain 0 failed");
  if(!result) {
    Curl_cfchain_add(&conn->chain, cf0);
    cf0->connected = tc->c0_connected;
    if(tc->c0_shutdown)
      conn->chain.shutdown_start_ms = 100;
  }

  Curl_pollset_init(&ps);
  if(tc->xfer_io) {
    result = Curl_pollset_add_in(data, &ps, 7);
    fail_unless(!result, "preloading the pollset failed");
  }

  result = Curl_conn_adjust_pollset(data, conn, &ps);

  curl_msprintf(msg, "case %d: adjust_pollset failed", tc->id);
  fail_unless(!result, msg);
  curl_msprintf(msg, "case %d: chain 0 called %d times, expected %d",
                tc->id, ctx0.calls, tc->exp_c0_calls);
  fail_unless(ctx0.calls == tc->exp_c0_calls, msg);
  if(tc->c0_adds && tc->exp_c0_calls) {
    curl_msprintf(msg, "case %d: chain 0 did not add its socket", tc->id);
    fail_unless(ps.n > 0, msg);
  }

  Curl_pollset_cleanup(&ps);
  Curl_cfchain_cleanup(&conn->chain, data);
unit_test_abort:
  curlx_free(conn);
}

#ifndef CURL_DISABLE_FTP
static void t2606_ftp(struct Curl_easy *easy)
{
  struct cf_ftp_ctx ftp = { 0 };
  struct Curl_cfchain control = { 0 };
  struct Curl_cfilter top = { 0 };
  struct Curl_cfilter data_cf = { 0 };
  struct t2606_ctx data_ctx = { 0 };
  struct easy_pollset ps;
  CURLMstate saved_state = easy->mstate;

  top.cft = &Curl_cft_ftp;
  top.ctx = &ftp;
  top.chain = &control;
  control.sock = 42;
  data_cf.cft = &t2606_cft;
  data_cf.ctx = &data_ctx;
  data_cf.connected = TRUE;
  ftp.chain_data.cf = &data_cf;
  ftp.chain_data.sock = 43;

  Curl_pollset_init(&ps);
  easy->mstate = MSTATE_DOING_MORE;
  fail_unless(!Curl_pollset_add_in(easy, &ps, control.sock), "add CONTROL");
  fail_unless(!top.cft->adjust_pollset(&top, easy, &ps), "wait for 150");
  fail_unless(ps.n == 1 && Curl_pollset_want_recv(easy, &ps, control.sock),
              "early DATA must not wake a transfer waiting for 150");

  easy->mstate = MSTATE_PERFORMING;
  fail_unless(!top.cft->adjust_pollset(&top, easy, &ps), "receive DATA");
  fail_unless(ps.n == 1 &&
              Curl_pollset_want_recv(easy, &ps, ftp.chain_data.sock),
              "early 226 must not wake a transfer waiting for DATA");
  easy->mstate = saved_state;
  Curl_pollset_cleanup(&ps);
}
#endif

static CURLcode test_unit2606(const char *arg)
{
  CURL *easy;

  UNITTEST_BEGIN(t2606_setup(&easy))

  static const struct t2606_case TEST_CASES[] = {
    /* id, connected, shutdown, io, adds, calls */
    /* chain connected and quiet, transfer idle: nothing runs */
    { 1, TRUE,  FALSE, FALSE, FALSE, 0 },
    /* transfer wants IO: chain runs */
    { 2, TRUE,  FALSE, TRUE,  FALSE, 1 },
    /* chain 0 shutting down, chain 1 connected and quiet: only chain 0 */
    { 3, TRUE,  TRUE,  FALSE, FALSE, 1 },
    /* chain connecting */
    { 4, FALSE, FALSE, FALSE, FALSE, 1 },
    /* a socket added by connecting chain */
    { 5, FALSE, FALSE, FALSE, TRUE,  1 },
  };

  size_t i;

  for(i = 0; i < CURL_ARRAYSIZE(TEST_CASES); ++i) {
    t2606_run(easy, &TEST_CASES[i]);
  }
#ifndef CURL_DISABLE_FTP
  t2606_ftp(easy);
#endif

  UNITTEST_END(t2606_stop(easy))
}

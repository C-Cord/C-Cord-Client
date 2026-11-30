// SPDX-License-Identifier: AGPL-3.0-only WITH C-Cord-Extension-Exception
// Copyright (C) 2026 C-Cord contributors — see LICENSE and LICENSES/C-Cord-Extension-Exception.txt
// M5 DM calls (in-channel Discord-style call preview panel, compact call bar, incoming ring banner,
// header button) & the shared voice text prompt.
// Every call action is a session intent: the store only changes when the transport answers.
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "ui_internal.h"
#include "ui_style.h"
#include "ui_voice_surfaces.h"

#include <ccord/core/utf8.h>
#include <ccord/net/admin.h>

#define M(name) (ui->theme->m.name)
#define COL(name) (ui->theme->c.name)

typedef struct ui_call_participant_hit {
  ccord_id user_id;
  ccord_rect rect;
  bool connected;
  bool ringing;
  bool speaking;
  bool muted;
  bool deafened;
  bool streaming;
  bool video;
} ui_call_participant_hit;

typedef struct ui_call_state {
  const ccord_ui *owner;
  ccord_rect ring_accept, ring_decline;      // zero when nobody is ringing
  ccord_rect bar_body, bar_leave;            // bar/panel outer rect & Leave/Disconnect button
  ccord_id bar_channel;                      // non-zero when self is in a DM call
  bool preview_visible;
  ccord_id preview_channel;
  ccord_rect preview_rect;
  ccord_rect preview_mute, preview_deaf, preview_cam, preview_screen;
  ccord_rect preview_join, preview_decline, preview_collapse, preview_stage;
  size_t preview_part_count;
  ui_call_participant_hit preview_parts[UI_CALL_PREVIEW_MAX];
  bool preview_collapsed;
  ccord_id collapsed_channel;
  ccord_rect header_btn;                     // zero when the selected channel is not a DM
  ccord_id header_channel;
  bool header_is_leave;
  bool prompt_open;
  ui_voice_prompt_kind prompt_kind;
  ccord_id prompt_channel;
  ccord_text_edit prompt_edit;
  bool prompt_edit_init;
  ccord_rect prompt_box, prompt_input, prompt_ok, prompt_cancel;
} ui_call_state;

static ui_call_state g_call;

static void prompt_reset(ui_call_state *st)
{
  if (st->prompt_edit_init) {
    ccord_text_edit_free(&st->prompt_edit);
    st->prompt_edit_init = false;
  }
  st->prompt_open = false;
}

// Owner-tracked static state (struct ccord_ui is owned by ui.c and cannot grow new fields).
// A prompt left open by a destroyed ui whose address got reused heals itself here.
static ui_call_state *call_state(const ccord_ui *ui)
{
  if (g_call.owner != ui) {
    prompt_reset(&g_call);
    memset(&g_call, 0, sizeof g_call);
    g_call.owner = ui;
  } else if (g_call.prompt_open && ui->modal_kind != UI_MODAL_EDIT_CHANNEL) {
    prompt_reset(&g_call);
  }
  return &g_call;
}

static bool call_reduced_motion(const ccord_ui *ui)
{
  return !ui || ui->anim.reduced_motion || ui->settings_reduced_motion;
}

// The DM voice state of self, when connected to a call (channel_id != 0).
static const ccord_voice_state *self_call_voice(const ccord_ui *ui)
{
  if (!ui || !ui->d.store) return nullptr;
  ccord_id self = ccord_store_self_id(ui->d.store);
  const ccord_voice_state *v = ccord_store_voice_user(ui->d.store, CCORD_DM_GUILD_ID, self);
  return (v && v->channel_id != CCORD_ID_NONE) ? v : nullptr;
}

// Selected DM or Group DM channel that currently has an active or ringing call (either self is in it,
// a CALL_CREATE/CALL_UPDATE is active, or at least one peer is connected in its voice states).
static const ccord_channel *call_preview_channel(const ccord_ui *ui)
{
  if (!ui || !ui->d.store) return nullptr;
  if (ui->discovery_open || ui_panels_has_active_full_view(ui) || ui->stage_channel != CCORD_ID_NONE ||
      ui_is_dm_friends_view(ui) || ui_is_dm_requests_view(ui) || ui_is_loading_screen(ui) ||
      ui_is_login_screen(ui)) {
    return nullptr;
  }
  const ccord_channel *ch = ui_selected_channel(ui);
  if (!ch || ch->guild_id != CCORD_DM_GUILD_ID) return nullptr;
  const ccord_voice_state *self_v = self_call_voice(ui);
  if (self_v && self_v->channel_id == ch->id) return ch;
  const ccord_call_state *call = ccord_store_call(ui->d.store, ch->id);
  if ((call && call->active) || ccord_store_voice_count(ui->d.store, ch->id) > 0) return ch;
  return nullptr;
}

static bool call_user_is_ringing(const ccord_call_state *call, ccord_id uid)
{
  if (!call || !call->active || uid == CCORD_ID_NONE) return false;
  for (size_t i = 0; i < call->ringing_count; i++) {
    if (call->ringing[i] == uid) return true;
  }
  return false;
}

void ui_call_free(ccord_ui *ui)
{
  (void)ui;
  prompt_reset(&g_call);
  memset(&g_call, 0, sizeof g_call);
}

// True whenever self is connected to a DM call with a known channel.
bool ui_call_bar_active(const ccord_ui *ui)
{
  if (!ui) return false;
  const ccord_voice_state *v = self_call_voice(ui);
  return v && ccord_store_channel(ui->d.store, v->channel_id) != nullptr;
}

// True when the currently viewed DM / Group DM has an active/incoming call and is expanded.
bool ui_call_preview_active(const ccord_ui *ui)
{
  const ccord_channel *ch = call_preview_channel(ui);
  if (!ch) return false;
  const ui_call_state *st = call_state(ui);
  if (st->preview_collapsed && st->collapsed_channel == ch->id) return false;
  return true;
}

float ui_call_strip_height_for(const ccord_ui *ui, float avail_h)
{
  if (!ui || ui->discovery_open || ui_panels_has_active_full_view(ui) || ui->stage_channel != CCORD_ID_NONE ||
      ui_is_loading_screen(ui) || ui_is_login_screen(ui)) {
    return 0.0f;
  }
  const ccord_channel *pch = call_preview_channel(ui);
  if (pch) {
    const ui_call_state *st = call_state(ui);
    bool collapsed = st->preview_collapsed && st->collapsed_channel == pch->id;
    if (!collapsed && avail_h >= 250.0f) {
      float desired = ui->mobile_layout ? 204.0f : 220.0f;
      if (avail_h < desired + 180.0f) {
        desired = floorf(fmaxf(156.0f, avail_h * 0.44f));
      }
      return desired;
    }
    return avail_h > UI_CALL_BAR_H + 40.0f ? UI_CALL_BAR_H : 0.0f;
  }
  if (ui_call_bar_active(ui)) {
    return avail_h > UI_CALL_BAR_H + 40.0f ? UI_CALL_BAR_H : 0.0f;
  }
  return 0.0f;
}

ccord_rect ui_call_bar_rect(const ccord_ui *ui)
{
  if (!ui || ui->built_call_strip_h <= 0.0f) return (ccord_rect){0, 0, 0, 0};
  if (ui->discovery_open || ui_panels_has_active_full_view(ui) || ui->stage_channel != CCORD_ID_NONE) {
    return (ccord_rect){0, 0, 0, 0};
  }
  ccord_rect ma = ui_rect(ui->layout.message_area);
  if (ma.w <= 0.0f) return (ccord_rect){0, 0, 0, 0};
  return (ccord_rect){ma.x, ma.y - ui->built_call_strip_h, ma.w, ui->built_call_strip_h};
}

ccord_id ui_call_participant_at(const ccord_ui *ui, float x, float y)
{
  if (!ui) return CCORD_ID_NONE;
  const ui_call_state *st = call_state(ui);
  if (!st->preview_visible) return CCORD_ID_NONE;
  for (size_t i = 0; i < st->preview_part_count; i++) {
    if (st->preview_parts[i].rect.w > 0.0f && ui_in_rect(x, y, st->preview_parts[i].rect)) {
      return st->preview_parts[i].user_id;
    }
  }
  return CCORD_ID_NONE;
}

static void call_intent(ccord_ui *ui, ccord_id channel_id, bool join)
{
  if (!ui->d.session) {
    ui_notice(ui, "Not connected");
    return;
  }
  ccord_error err;
  ccord_status st = join ? ccord_session_call_join(ui->d.session, channel_id, &err)
                         : ccord_session_call_leave(ui->d.session, channel_id, &err);
  if (st != CCORD_OK) {
    ui_notice(ui, "Call failed: %s", err.message);
    return;
  }
  if (join) {
    ccord_error serr;
    (void)ccord_session_select_channel(ui->d.session, channel_id, &serr);
  }
  ui->dirty = true;
}

// ---------------------------------------------------------------- circular avatar helper

static uint32_t call_fast_luma(ccord_color c)
{
  return 299u * (uint32_t)c.r + 587u * (uint32_t)c.g + 114u * (uint32_t)c.b;
}

static ccord_color call_avatar_fg(const ccord_ui *ui, ccord_color bg)
{
  uint32_t lb = call_fast_luma(bg);
  uint32_t lw = call_fast_luma(COL(text_on_brand));
  if (lw >= 128000u) return lb <= 150000u ? COL(text_on_brand) : COL(bg_tertiary);
  return lb >= 105000u ? COL(text_on_brand) : COL(bg_tertiary);
}

static void draw_call_circle_avatar(ccord_ui *ui, ccord_renderer *r, const ccord_user *u,
                                    float cx, float cy, float size, ccord_color surface_bg, bool dim)
{
  float rad = size * 0.5f;
  ccord_rect dst = {cx - rad, cy - rad, size, size};
  uint8_t tex_a = dim ? 150u : 255u;
  char url[256];
  if (u && ui_user_avatar_url(u, url, sizeof url) && ui_ensure_media(ui, r, url)) {
    ccord_draw_texture_rounded_anim(r, url, dst, rad, tex_a, !call_reduced_motion(ui));
    ui->dbg_avatar_textures_drawn++;
    return;
  }
  ccord_color bg = ui_user_color(ui, u ? u->avatar_palette : 0u);
  if (dim) bg = ui_mix(bg, surface_bg, 0.48f);
  ccord_draw_circle(r, cx, cy, rad, bg);
  char init[8] = "?";
  if (u && u->name && u->name[0]) {
    size_t l = ccord_utf8_next(u->name, strlen(u->name), 0);
    if (l > 4u) l = 4u;
    memcpy(init, u->name, l);
    init[l] = '\0';
    if (l == 1u && init[0] >= 'a' && init[0] <= 'z') init[0] = (char)(init[0] - 'a' + 'A');
  }
  ccord_text_style ts = ui_style(ui, CCORD_FONT_BOLD, size * 0.40f, call_avatar_fg(ui, bg));
  ccord_vec2 tm = ccord_text_measure(r, init, strlen(init), &ts, 0.0f);
  ccord_text_draw(r, init, strlen(init), cx - tm.x * 0.5f, cy - tm.y * 0.5f, &ts, 0.0f);
}

// ---------------------------------------------------------------- participant gathering

static size_t call_gather_participants(const ccord_ui *ui, const ccord_channel *ch, const ccord_call_state *call,
                                       bool self_here, ui_call_participant_hit *out, size_t cap,
                                       size_t *out_total, size_t *out_connected, size_t *out_ringing)
{
  size_t count = 0, total = 0, conn = 0, ring = 0;
  ccord_id self_id = ccord_store_self_id(ui->d.store);

  // 1. Connected voice participants in this DM / Group DM.
  size_t vn = ccord_store_voice_count(ui->d.store, ch->id);
  for (size_t i = 0; i < vn; i++) {
    const ccord_voice_state *vs = ccord_store_voice_at(ui->d.store, ch->id, i);
    if (!vs || vs->user_id == CCORD_ID_NONE) continue;
    conn++;
    total++;
    if (count < cap) {
      bool muted = vs->self_mute || vs->mute;
      bool deaf = vs->self_deaf || vs->deaf;
      bool speaking = ccord_store_user_speaking(ui->d.store, vs->user_id) && !muted && !vs->suppress;
      out[count++] = (ui_call_participant_hit){
        .user_id = vs->user_id,
        .connected = true,
        .ringing = false,
        .speaking = speaking,
        .muted = muted,
        .deafened = deaf,
        .streaming = vs->self_stream,
        .video = vs->self_video,
      };
    }
  }

  // 2. Ringing recipients who have not connected yet.
  if (call && call->active) {
    for (size_t i = 0; i < call->ringing_count; i++) {
      ccord_id uid = call->ringing[i];
      if (uid == CCORD_ID_NONE) continue;
      if (!self_here && uid == self_id) continue;   // incoming ring to self: caller is already shown above
      bool dup = false;
      for (size_t k = 0; k < vn; k++) {
        const ccord_voice_state *vs = ccord_store_voice_at(ui->d.store, ch->id, k);
        if (vs && vs->user_id == uid) { dup = true; break; }
      }
      if (dup) continue;
      ring++;
      total++;
      if (count < cap) {
        out[count++] = (ui_call_participant_hit){
          .user_id = uid,
          .connected = false,
          .ringing = true,
        };
      }
    }
  }

  // 3. Fallback when a call is active on a 1:1 DM before voice states arrive: show the recipient.
  if (count == 0 && !ui_channel_is_group_dm(ch)) {
    const ccord_user *du = ui_dm_recipient(ui, ch);
    ccord_id uid = du ? du->id : ch->user_id;
    if (uid != CCORD_ID_NONE) {
      ring++;
      total++;
      out[count++] = (ui_call_participant_hit){
        .user_id = uid,
        .connected = false,
        .ringing = true,
      };
    }
  }

  if (out_total) *out_total = total;
  if (out_connected) *out_connected = conn;
  if (out_ringing) *out_ringing = ring;
  return count;
}

// ---------------------------------------------------------------- call preview panel & compact bar

static void reset_panel_hits(ui_call_state *st)
{
  st->bar_body = st->bar_leave = (ccord_rect){0, 0, 0, 0};
  st->bar_channel = CCORD_ID_NONE;
  st->preview_visible = false;
  st->preview_channel = CCORD_ID_NONE;
  st->preview_rect = (ccord_rect){0, 0, 0, 0};
  st->preview_mute = st->preview_deaf = st->preview_cam = st->preview_screen = (ccord_rect){0, 0, 0, 0};
  st->preview_join = st->preview_decline = st->preview_collapse = st->preview_stage = (ccord_rect){0, 0, 0, 0};
  st->preview_part_count = 0;
}

static void draw_call_preview_panel(ccord_ui *ui, ccord_renderer *r, ui_call_state *st,
                                    const ccord_channel *ch, const ccord_voice_state *self_v, ccord_rect box)
{
  ccord_id self_id = ccord_store_self_id(ui->d.store);
  bool self_here = self_v && self_v->channel_id == ch->id;
  const ccord_call_state *call = ccord_store_call(ui->d.store, ch->id);
  bool self_ringing = !self_here && call_user_is_ringing(call, self_id);
  bool compact_h = box.h < 185.0f;

  st->bar_body = box;
  st->bar_channel = self_here ? ch->id : CCORD_ID_NONE;
  st->preview_visible = true;
  st->preview_channel = ch->id;
  st->preview_rect = box;

  // Discord-like dark call stage surface with crisp bottom border.
  ccord_color bg = COL(bg_tertiary);
  ccord_draw_rect(r, box, bg);
  ccord_draw_rect(r, (ccord_rect){box.x, box.y + box.h - 1.0f, box.w, 1.0f}, COL(border_subtle));
  ccord_push_clip(r, box);

  size_t total_parts = 0, n_conn = 0, n_ring = 0;
  st->preview_part_count = call_gather_participants(ui, ch, call, self_here, st->preview_parts,
                                                    UI_CALL_PREVIEW_MAX, &total_parts, &n_conn, &n_ring);

  // ---- Top status bar ----
  float top_h = compact_h ? 26.0f : 32.0f;
  float hdr_cy = box.y + top_h * 0.5f;
  float right_x = box.x + box.w - 10.0f;
  float chip_h = compact_h ? 20.0f : 24.0f;
  float chip_y = hdr_cy - chip_h * 0.5f;

  // Collapse toggle (chevron up -> minimize to compact 36 px bar).
  float col_w = compact_h ? 24.0f : 26.0f;
  st->preview_collapse = (ccord_rect){right_x - col_w, chip_y, col_w, chip_h};
  bool col_hov = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->preview_collapse);
  ccord_draw_rrect(r, st->preview_collapse, 5.0f, col_hov ? COL(bg_item_hover) : COL(bg_secondary));
  ui_icon_chevron(r, st->preview_collapse.x + st->preview_collapse.w * 0.5f,
                  st->preview_collapse.y + st->preview_collapse.h * 0.5f, 8.0f, ICON_UP,
                  col_hov ? COL(text_header) : COL(text_secondary));
  right_x = st->preview_collapse.x - 6.0f;

  // Stage / Pop-out button when self is connected (jumps to full Voice / Stream Stage for video tiles / sliders).
  if (self_here && box.w >= 300.0f) {
    float sw = compact_h ? 50.0f : 56.0f;
    st->preview_stage = (ccord_rect){right_x - sw, chip_y, sw, chip_h};
    bool shv = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->preview_stage);
    ccord_draw_rrect(r, st->preview_stage, 5.0f, shv ? COL(bg_item_hover) : COL(bg_secondary));
    ccord_text_style sts = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small) - 3.0f,
                                    shv ? COL(text_header) : COL(text_secondary));
    ccord_vec2 sm = ccord_text_measure(r, "Stage", 5, &sts, 0.0f);
    ccord_text_draw(r, "Stage", 5, st->preview_stage.x + (st->preview_stage.w - sm.x) * 0.5f,
                    st->preview_stage.y + (st->preview_stage.h - sm.y) * 0.5f, &sts, 0.0f);
    right_x = st->preview_stage.x - 6.0f;
  }

  // Left icon & status label.
  if (self_ringing || (self_here && n_conn <= 1u && n_ring > 0u)) {
    ui_icon_phone_call(r, box.x + 20.0f, hdr_cy, 15.0f, COL(status_online));
  } else {
    ui_icon_speaker(r, box.x + 20.0f, hdr_cy, 15.0f, COL(status_online));
  }
  char hdr[224];
  const char *dm_name = ui_dm_display_name(ui, ch);
  if (self_here) {
    if (n_conn <= 1u && n_ring > 0u) {
      snprintf(hdr, sizeof hdr, "Calling %s\xE2\x80\xA6", dm_name);
    } else {
      int n = snprintf(hdr, sizeof hdr, "In Call");
      if (call && call->region[0]) n += snprintf(hdr + n, sizeof hdr - (size_t)n, " \xC2\xB7 %s", call->region);
      snprintf(hdr + n, sizeof hdr - (size_t)n, " \xC2\xB7 %zu connected", n_conn);
    }
  } else if (self_ringing) {
    snprintf(hdr, sizeof hdr, "Incoming Call \xE2\x80\x94 %s", dm_name);
  } else {
    int n = snprintf(hdr, sizeof hdr, "Ongoing Call");
    if (call && call->region[0]) n += snprintf(hdr + n, sizeof hdr - (size_t)n, " \xC2\xB7 %s", call->region);
    snprintf(hdr + n, sizeof hdr - (size_t)n, " \xC2\xB7 %zu in call", n_conn);
  }
  ccord_text_style hts = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small) - (compact_h ? 1.0f : 0.0f),
                                  COL(text_header));
  float hdr_max_w = fmaxf(right_x - (box.x + 36.0f) - 4.0f, 40.0f);
  ccord_text_draw_ellipsis(r, hdr, strlen(hdr), box.x + 36.0f,
                           hdr_cy - ui_line_h(ui, hts.size) * 0.5f, hdr_max_w, &hts);

  // ---- Bottom control strip metrics (computed early so the avatar stage centers cleanly above it) ----
  float btn_sz = compact_h ? 34.0f : 42.0f;
  float pad_b = compact_h ? 10.0f : 14.0f;
  float ctl_y = box.y + box.h - btn_sz - pad_b;

  // ---- Center participant avatars ----
  float stage_top = box.y + top_h + 2.0f;
  float stage_bot = ctl_y - (compact_h ? 6.0f : 10.0f);
  float stage_h = fmaxf(stage_bot - stage_top, 40.0f);
  size_t vis_n = st->preview_part_count;
  float max_row_w = fmaxf(box.w - 28.0f, 80.0f);
  float min_slot_w = compact_h ? 62.0f : 72.0f;
  size_t fit_slots = (size_t)(max_row_w / min_slot_w);
  if (fit_slots < 1u) fit_slots = 1u;
  if (fit_slots > UI_CALL_PREVIEW_MAX) fit_slots = UI_CALL_PREVIEW_MAX;
  size_t overflow = 0;
  if (total_parts > fit_slots && fit_slots >= 2u) {
    vis_n = fit_slots - 1u;
    if (vis_n > st->preview_part_count) vis_n = st->preview_part_count;
    overflow = total_parts - vis_n;
  } else if (vis_n > fit_slots) {
    vis_n = fit_slots;
    overflow = total_parts > vis_n ? total_parts - vis_n : 0u;
  }
  size_t draw_slots = vis_n + (overflow > 0u ? 1u : 0u);
  if (draw_slots > 0u) {
    float gap = compact_h ? 10.0f : 16.0f;
    float slot_w = (max_row_w - gap * (float)(draw_slots - 1u)) / (float)draw_slots;
    float max_sw = compact_h ? 92.0f : 112.0f;
    if (slot_w > max_sw) slot_w = max_sw;
    float av_sz = compact_h ? 50.0f : 68.0f;
    if (av_sz > slot_w - 14.0f) av_sz = fmaxf(38.0f, slot_w - 14.0f);
    float name_h = compact_h ? 16.0f : 20.0f;
    if (av_sz + name_h + 10.0f > stage_h) {
      av_sz = fmaxf(36.0f, stage_h - name_h - 10.0f);
    }
    float total_w = (float)draw_slots * slot_w + (float)(draw_slots - 1u) * gap;
    float x0 = box.x + (box.w - total_w) * 0.5f;
    float block_h = av_sz + 6.0f + name_h;
    float av_cy = stage_top + (stage_h - block_h) * 0.5f + av_sz * 0.5f;
    float rad = av_sz * 0.5f;
    float pulse = call_reduced_motion(ui)
                    ? 0.45f
                    : (0.5f + 0.5f * sinf((float)(ui->now_ms % 1400u) * (6.2831853f / 1400.0f)));

    for (size_t i = 0; i < st->preview_part_count; i++) {
      if (i >= vis_n) {
        st->preview_parts[i].rect = (ccord_rect){0, 0, 0, 0};
        continue;
      }
      ui_call_participant_hit *p = &st->preview_parts[i];
      float sx = x0 + (float)i * (slot_w + gap);
      float cx = sx + slot_w * 0.5f;
      p->rect = (ccord_rect){sx, stage_top, slot_w, stage_h};
      bool hov = ui->mouse_in && ui_in_rect(ui->mx, ui->my, p->rect);

      // Outer speaking / ringing / subtle hover ring.
      if (p->connected && p->speaking) {
        ccord_draw_circle(r, cx, av_cy, rad + 3.5f, COL(status_online));
        ccord_draw_circle(r, cx, av_cy, rad + 1.2f, bg);
      } else if (p->ringing) {
        ccord_draw_circle(r, cx, av_cy, rad + 2.5f + pulse * 4.5f,
                          ui_alpha(COL(status_online), 0.14f + 0.28f * (1.0f - pulse)));
        ccord_draw_circle(r, cx, av_cy, rad + 1.8f, ui_alpha(COL(text_muted), 0.50f));
      } else if (hov) {
        ccord_draw_circle(r, cx, av_cy, rad + 2.5f, COL(border_subtle));
      } else {
        ccord_draw_circle(r, cx, av_cy, rad + 1.2f, ui_alpha(COL(border_subtle), 0.65f));
      }

      const ccord_user *u = ccord_store_user(ui->d.store, p->user_id);
      draw_call_circle_avatar(ui, r, u, cx, av_cy, av_sz, bg, p->ringing);

      // Top-right LIVE or camera badge for connected participants.
      if (p->connected && p->streaming) {
        ccord_rect lb = {cx + rad - 24.0f, av_cy - rad - 2.0f, 34.0f, 15.0f};
        ccord_draw_rrect(r, lb, 4.0f, COL(danger));
        ccord_text_style ls = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small) - 5.0f, COL(text_on_brand));
        ccord_vec2 lm = ccord_text_measure(r, "LIVE", 4, &ls, 0.0f);
        ccord_text_draw(r, "LIVE", 4, lb.x + (lb.w - lm.x) * 0.5f, lb.y + (lb.h - lm.y) * 0.5f, &ls, 0.0f);
      } else if (p->connected && p->video) {
        float bx = cx + rad * 0.72f, by = av_cy - rad * 0.72f;
        ccord_draw_circle(r, bx, by, 10.5f, bg);
        ccord_draw_circle(r, bx, by, 8.5f, COL(status_online));
        ui_icon_camera(r, bx, by, 10.0f, COL(text_on_brand), true);
      }

      // Bottom-right muted / deafened circular status badge.
      if (p->connected && (p->deafened || p->muted)) {
        float bx = cx + rad * 0.72f, by = av_cy + rad * 0.72f;
        float br = compact_h ? 9.5f : 11.0f;
        ccord_draw_circle(r, bx, by, br + 2.0f, bg);
        ccord_draw_circle(r, bx, by, br, COL(bg_secondary));
        if (p->deafened) ui_icon_headphones(r, bx, by, br * 1.15f, COL(danger), true);
        else ui_icon_mic(r, bx, by, br * 1.15f, COL(danger), true);
      }

      // Centered display name (and "Ringing…" hint when ringing).
      const char *uname = (u && u->name && u->name[0]) ? u->name : "Unknown";
      ccord_text_style ns = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small) - (compact_h ? 2.0f : 1.0f),
                                     p->ringing ? COL(text_muted) : COL(text_header));
      float max_nw = fmaxf(slot_w - 4.0f, 24.0f);
      ccord_vec2 nm = ccord_text_measure(r, uname, strlen(uname), &ns, 0.0f);
      float nx = nm.x < max_nw ? (cx - nm.x * 0.5f) : (sx + 2.0f);
      float ny = av_cy + rad + (compact_h ? 4.0f : 7.0f);
      ccord_text_draw_ellipsis(r, uname, strlen(uname), nx, ny, max_nw, &ns);
      if (p->ringing && !compact_h) {
        ccord_text_style rs = ui_style(ui, CCORD_FONT_REGULAR, M(font_size_small) - 4.0f, COL(text_muted));
        const char *rlbl = "Ringing\xE2\x80\xA6";
        ccord_vec2 rm = ccord_text_measure(r, rlbl, strlen(rlbl), &rs, 0.0f);
        ccord_text_draw(r, rlbl, strlen(rlbl), cx - rm.x * 0.5f, ny + ui_line_h(ui, ns.size) - 1.0f, &rs, 0.0f);
      }
    }

    if (overflow > 0u) {
      float sx = x0 + (float)vis_n * (slot_w + gap);
      float cx = sx + slot_w * 0.5f;
      ccord_draw_circle(r, cx, av_cy, rad, COL(bg_secondary));
      char ov[24];
      snprintf(ov, sizeof ov, "+%zu", overflow);
      ccord_text_style os = ui_style(ui, CCORD_FONT_BOLD, av_sz * 0.32f, COL(text_secondary));
      ccord_vec2 om = ccord_text_measure(r, ov, strlen(ov), &os, 0.0f);
      ccord_text_draw(r, ov, strlen(ov), cx - om.x * 0.5f, av_cy - om.y * 0.5f, &os, 0.0f);
    }
  }

  // ---- Bottom centered Discord-style call controls ----
  if (self_here) {
    bool deaf = self_v->self_deaf || (ui->d.session && ccord_session_voice_deafened(ui->d.session));
    bool muted = self_v->self_mute || deaf || (ui->d.session && ccord_session_voice_muted(ui->d.session));
    bool cam_on = ui->camera_on || self_v->self_video;
    const ccord_stream_state *sst = ccord_store_stream(ui->d.store);
    bool streaming = (sst && sst->active) || self_v->self_stream;

    float bgap = compact_h ? 10.0f : 14.0f;
    float row_w = 5.0f * btn_sz + 4.0f * bgap;
    float bx = box.x + (box.w - row_w) * 0.5f;
    st->preview_cam = (ccord_rect){bx, ctl_y, btn_sz, btn_sz}; bx += btn_sz + bgap;
    st->preview_screen = (ccord_rect){bx, ctl_y, btn_sz, btn_sz}; bx += btn_sz + bgap;
    st->preview_mute = (ccord_rect){bx, ctl_y, btn_sz, btn_sz}; bx += btn_sz + bgap;
    st->preview_deaf = (ccord_rect){bx, ctl_y, btn_sz, btn_sz}; bx += btn_sz + bgap;
    st->bar_leave = (ccord_rect){bx, ctl_y, btn_sz, btn_sz};

    const ccord_rect btns[5] = {st->preview_cam, st->preview_screen, st->preview_mute, st->preview_deaf, st->bar_leave};
    const ccord_color bgs[5] = {
      cam_on ? COL(status_online) : COL(bg_secondary),
      streaming ? COL(brand) : COL(bg_secondary),
      muted ? COL(danger) : COL(bg_secondary),
      deaf ? COL(danger) : COL(bg_secondary),
      COL(danger),
    };
    const ccord_color fgs[5] = {
      cam_on ? COL(text_on_brand) : COL(text_header),
      streaming ? COL(text_on_brand) : COL(text_header),
      muted ? COL(text_on_brand) : COL(text_header),
      deaf ? COL(text_on_brand) : COL(text_header),
      COL(text_on_brand),
    };
    const char *tips[5] = {
      cam_on ? "Turn Off Camera" : "Turn On Camera",
      streaming ? "Screen Share Options" : "Share Your Screen",
      muted ? "Unmute" : "Mute",
      deaf ? "Undeafen" : "Deafen",
      "Disconnect",
    };
    float ic_sz = compact_h ? 16.0f : 19.0f;
    for (int i = 0; i < 5; i++) {
      bool bhv = ui->mouse_in && ui_in_rect(ui->mx, ui->my, btns[i]);
      ccord_color fill = bhv ? ui_mix(bgs[i], COL(bg_item_hover), 0.30f) : bgs[i];
      ccord_draw_rrect(r, btns[i], btn_sz * 0.5f, fill);
      float cx = btns[i].x + btns[i].w * 0.5f, cy = btns[i].y + btns[i].h * 0.5f;
      if (i == 0) ui_icon_camera(r, cx, cy, ic_sz, fgs[i], cam_on);
      else if (i == 1) ui_icon_screen(r, cx, cy, ic_sz, fgs[i]);
      else if (i == 2) ui_icon_mic(r, cx, cy, ic_sz, fgs[i], muted);
      else if (i == 3) ui_icon_headphones(r, cx, cy, ic_sz, fgs[i], deaf);
      else ui_icon_disconnect(r, cx, cy, ic_sz - 1.0f, fgs[i]);
      if (bhv && !ui->touch_mode) {
        uis_tooltip(ui, r, btns[i], tips[i], UIS_TIP_ABOVE, (uint64_t)0xCA110000U + (uint64_t)i);
      }
    }
  } else {
    // Self is not connected yet: show prominent Discord-style Join Call (and Decline when rung).
    float join_w = compact_h ? 114.0f : 132.0f;
    float dec_w = self_ringing ? (compact_h ? 96.0f : 108.0f) : 0.0f;
    float gap = self_ringing ? 12.0f : 0.0f;
    float row_w = join_w + gap + dec_w;
    float bx = box.x + (box.w - row_w) * 0.5f;

    st->preview_join = (ccord_rect){bx, ctl_y, join_w, btn_sz};
    bool jhv = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->preview_join);
    ccord_draw_rrect(r, st->preview_join, btn_sz * 0.5f,
                     jhv ? ui_mix(COL(status_online), COL(bg_item_hover), 0.22f) : COL(status_online));
    ccord_text_style bs = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small), COL(text_on_brand));
    ccord_vec2 jt = ccord_text_measure(r, "Join Call", 9, &bs, 0.0f);
    float j_inner_w = 18.0f + jt.x;
    float jx0 = st->preview_join.x + (st->preview_join.w - j_inner_w) * 0.5f;
    ui_icon_phone_call(r, jx0 + 6.0f, st->preview_join.y + st->preview_join.h * 0.5f, 14.0f, COL(text_on_brand));
    ccord_text_draw(r, "Join Call", 9, jx0 + 18.0f, st->preview_join.y + (st->preview_join.h - jt.y) * 0.5f, &bs, 0.0f);

    if (self_ringing) {
      st->preview_decline = (ccord_rect){bx + join_w + gap, ctl_y, dec_w, btn_sz};
      bool dhv = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->preview_decline);
      ccord_draw_rrect(r, st->preview_decline, btn_sz * 0.5f,
                       dhv ? ui_mix(COL(danger), COL(bg_item_hover), 0.22f) : COL(danger));
      ccord_vec2 dt = ccord_text_measure(r, "Decline", 7, &bs, 0.0f);
      float d_inner_w = 16.0f + dt.x;
      float dx0 = st->preview_decline.x + (st->preview_decline.w - d_inner_w) * 0.5f;
      ui_icon_close(r, dx0 + 5.0f, st->preview_decline.y + st->preview_decline.h * 0.5f, 11.0f, COL(text_on_brand));
      ccord_text_draw(r, "Decline", 7, dx0 + 16.0f,
                      st->preview_decline.y + (st->preview_decline.h - dt.y) * 0.5f, &bs, 0.0f);
    }
  }

  ccord_pop_clip(r);
}

static void draw_compact_call_bar(ccord_ui *ui, ccord_renderer *r, ui_call_state *st,
                                  const ccord_voice_state *self_v, const ccord_channel *pch, ccord_rect bar)
{
  const ccord_channel *ch = self_v ? ccord_store_channel(ui->d.store, self_v->channel_id) : pch;
  if (!ch) return;
  bool self_in = self_v && self_v->channel_id == ch->id;
  bool on_this_channel = pch && pch->id == ch->id;

  st->bar_body = bar;
  st->bar_channel = self_in ? ch->id : CCORD_ID_NONE;
  st->preview_channel = on_this_channel ? ch->id : CCORD_ID_NONE;

  ccord_draw_rect(r, bar, COL(bg_secondary));
  ccord_draw_rect(r, (ccord_rect){bar.x, bar.y + bar.h - 1.0f, bar.w, 1.0f}, COL(border_subtle));
  ui_icon_speaker(r, bar.x + 18.0f, bar.y + bar.h * 0.5f, 16.0f, COL(status_online));

  float lbh = ui->mobile_layout ? 32.0f : 26.0f;
  float right_x = bar.x + bar.w - 10.0f;

  // Expand chevron when currently viewing the call's DM channel in collapsed state.
  if (on_this_channel) {
    st->preview_collapse = (ccord_rect){right_x - 26.0f, bar.y + (bar.h - lbh) * 0.5f, 26.0f, lbh};
    bool ehv = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->preview_collapse);
    ccord_draw_rrect(r, st->preview_collapse, 5.0f, ehv ? COL(bg_item_hover) : COL(bg_tertiary));
    ui_icon_chevron(r, st->preview_collapse.x + st->preview_collapse.w * 0.5f,
                    st->preview_collapse.y + st->preview_collapse.h * 0.5f, 8.0f, ICON_DOWN,
                    ehv ? COL(text_header) : COL(text_secondary));
    right_x = st->preview_collapse.x - 6.0f;
  }

  ccord_text_style bs = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small) - 1.0f, COL(text_on_brand));
  if (self_in) {
    st->bar_leave = (ccord_rect){right_x - 86.0f, bar.y + (bar.h - lbh) * 0.5f, 86.0f, lbh};
    bool hov = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->bar_leave);
    ccord_draw_rrect(r, st->bar_leave, 5.0f, hov ? ui_mix(COL(danger), COL(bg_item_hover), 0.25f) : COL(danger));
    ccord_vec2 lt = ccord_text_measure(r, "Leave", 5, &bs, 0.0f);
    ccord_text_draw(r, "Leave", 5, st->bar_leave.x + (st->bar_leave.w - lt.x) * 0.5f,
                    st->bar_leave.y + (st->bar_leave.h - lt.y) * 0.5f, &bs, 0.0f);
    right_x = st->bar_leave.x - 10.0f;
  } else {
    st->preview_join = (ccord_rect){right_x - 86.0f, bar.y + (bar.h - lbh) * 0.5f, 86.0f, lbh};
    bool hov = ui->mouse_in && ui_in_rect(ui->mx, ui->my, st->preview_join);
    ccord_draw_rrect(r, st->preview_join, 5.0f,
                     hov ? ui_mix(COL(status_online), COL(bg_item_hover), 0.25f) : COL(status_online));
    ccord_vec2 jt = ccord_text_measure(r, "Join Call", 9, &bs, 0.0f);
    ccord_text_draw(r, "Join Call", 9, st->preview_join.x + (st->preview_join.w - jt.x) * 0.5f,
                    st->preview_join.y + (st->preview_join.h - jt.y) * 0.5f, &bs, 0.0f);
    right_x = st->preview_join.x - 10.0f;
  }

  const ccord_call_state *call = ccord_store_call(ui->d.store, ch->id);
  char line[224];
  int n = snprintf(line, sizeof line, "Call with %s", ui_dm_display_name(ui, ch));
  if (call && call->region[0]) n += snprintf(line + n, sizeof line - (size_t)n, " \xC2\xB7 %s", call->region);
  snprintf(line + n, sizeof line - (size_t)n, " \xC2\xB7 %zu connected", ccord_store_voice_count(ui->d.store, ch->id));
  ccord_text_style ts = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small), COL(text_header));
  ccord_text_draw_ellipsis(r, line, strlen(line), bar.x + 32.0f, bar.y + (bar.h - ui_line_h(ui, ts.size)) * 0.5f,
                           fmaxf(right_x - (bar.x + 32.0f), 40.0f), &ts);
}

void ui_call_draw_panel(ccord_ui *ui, ccord_renderer *r)
{
  if (!ui || !r) return;
  ui_call_state *st = call_state(ui);
  reset_panel_hits(st);
  if (ui->modal_kind != UI_MODAL_NONE || ui->settings_open || ui_is_login_screen(ui) || ui_is_loading_screen(ui)) {
    return;
  }
  ccord_rect bar = ui_call_bar_rect(ui);
  if (bar.w <= 0.0f || bar.h <= 0.0f) return;

  const ccord_voice_state *self_v = self_call_voice(ui);
  const ccord_channel *pch = call_preview_channel(ui);
  if (pch && bar.h > UI_CALL_BAR_H + 8.0f) {
    draw_call_preview_panel(ui, r, st, pch, self_v, bar);
  } else if (self_v || pch) {
    draw_compact_call_bar(ui, r, st, self_v, pch, bar);
  }
}

// ---------------------------------------------------------------- floating incoming ring banner

void ui_call_draw(ccord_ui *ui, ccord_renderer *r)
{
  if (!ui || !r) return;
  ui_call_state *st = call_state(ui);
  st->ring_accept = st->ring_decline = (ccord_rect){0, 0, 0, 0};
  if (ui->modal_kind != UI_MODAL_NONE || ui->settings_open || ui_is_login_screen(ui)) return;

  // Incoming call: passive ring state from the session (CALL_CREATE), never a local guess.
  const ccord_call_state *ring = ui->d.session ? ccord_session_incoming_call(ui->d.session) : nullptr;
  if (ring) {
    const ccord_channel *ch = ccord_store_channel(ui->d.store, ring->channel_id);
    const char *who = ch ? ui_dm_display_name(ui, ch) : "Unknown";
    const ccord_user *caller = nullptr;
    if (ch) {
      if (!ui_channel_is_group_dm(ch)) {
        caller = ui_dm_recipient(ui, ch);
      } else if (ccord_store_voice_count(ui->d.store, ch->id) > 0) {
        const ccord_voice_state *cv = ccord_store_voice_at(ui->d.store, ch->id, 0);
        if (cv) caller = ccord_store_user(ui->d.store, cv->user_id);
      }
    }
    float sl = 8.0f + ui->safe_insets.left, sr = 8.0f + ui->safe_insets.right;
    float avail_w = fmaxf(ui->win_w - sl - sr, 240.0f);
    float bw = fminf(400.0f, avail_w), bh = ui->mobile_layout ? 68.0f : 64.0f;
    ccord_rect box = {sl + (avail_w - bw) * 0.5f, ui->safe_insets.top + 10.0f, bw, bh};
    ui_popup_begin(ui, r, "callring", 0, UI_POPUP_MS, 6.0f);
    ccord_draw_rrect(r, (ccord_rect){box.x - 1.0f, box.y - 1.0f, box.w + 2.0f, box.h + 2.0f}, 9.0f, COL(border_subtle));
    ccord_draw_rrect(r, box, 8.0f, COL(bg_floating));

    float av_cx = box.x + 28.0f, av_cy = box.y + bh * 0.5f;
    if (caller) {
      float pulse = call_reduced_motion(ui)
                      ? 0.45f
                      : (0.5f + 0.5f * sinf((float)(ui->now_ms % 1400u) * (6.2831853f / 1400.0f)));
      ccord_draw_circle(r, av_cx, av_cy, 19.0f + pulse * 3.0f,
                        ui_alpha(COL(status_online), 0.18f + 0.28f * (1.0f - pulse)));
      ccord_draw_circle(r, av_cx, av_cy, 18.0f, COL(status_online));
      draw_call_circle_avatar(ui, r, caller, av_cx, av_cy, 32.0f, COL(bg_floating), false);
    } else {
      ui_icon_phone_call(r, box.x + 24.0f, av_cy, 20.0f, COL(status_online));
    }

    float dec_w = bw < 350.0f ? 68.0f : 82.0f;
    float acc_w = bw < 350.0f ? 66.0f : 78.0f;
    float rbh = uis_btn_h_for(ui, 30.0f);
    st->ring_accept = (ccord_rect){box.x + box.w - 10.0f - acc_w, box.y + (bh - rbh) * 0.5f, acc_w, rbh};
    st->ring_decline = (ccord_rect){st->ring_accept.x - 6.0f - dec_w, st->ring_accept.y, dec_w, rbh};
    float text_x = caller ? (box.x + 54.0f) : (box.x + 42.0f);
    char line[160];
    snprintf(line, sizeof line, "Incoming call \xE2\x80\x94 %s", who);
    ccord_text_style ts = ui_style(ui, CCORD_FONT_BOLD, M(font_size_base), COL(text_header));
    ccord_text_draw_ellipsis(r, line, strlen(line), text_x, box.y + 10.0f,
                             fmaxf(st->ring_decline.x - text_x - 8.0f, 40.0f), &ts);
    ccord_text_style ss = ui_style(ui, CCORD_FONT_REGULAR, M(font_size_small) - 1.0f, COL(text_muted));
    const char *sub = "Ringing\xE2\x80\xA6";
    ccord_text_draw(r, sub, strlen(sub), text_x, box.y + 34.0f, &ss, 0.0f);
    ccord_draw_rrect(r, st->ring_decline, 5.0f, COL(danger));
    ccord_draw_rrect(r, st->ring_accept, 5.0f, COL(status_online));
    ccord_text_style bs = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small), COL(text_on_brand));
    ccord_vec2 dt = ccord_text_measure(r, "Decline", 7, &bs, 0.0f);
    ccord_vec2 at = ccord_text_measure(r, "Accept", 6, &bs, 0.0f);
    ccord_text_draw(r, "Decline", 7, st->ring_decline.x + (st->ring_decline.w - dt.x) * 0.5f,
                    st->ring_decline.y + (st->ring_decline.h - dt.y) * 0.5f, &bs, 0.0f);
    ccord_text_draw(r, "Accept", 6, st->ring_accept.x + (st->ring_accept.w - at.x) * 0.5f,
                    st->ring_accept.y + (st->ring_accept.h - at.y) * 0.5f, &bs, 0.0f);
    ui_popup_end(r);
  }
}

bool ui_call_click(ccord_ui *ui, float x, float y)
{
  if (!ui || ui->modal_kind != UI_MODAL_NONE || ui->settings_open) return false;
  ui_call_state *st = call_state(ui);

  // Floating incoming ring toast sits topmost.
  if (st->ring_accept.w > 0.0f && ui_in_rect(x, y, st->ring_accept)) {
    const ccord_call_state *ring = ui->d.session ? ccord_session_incoming_call(ui->d.session) : nullptr;
    if (ring) call_intent(ui, ring->channel_id, true);
    return true;
  }
  if (st->ring_decline.w > 0.0f && ui_in_rect(x, y, st->ring_decline)) {
    const ccord_call_state *ring = ui->d.session ? ccord_session_incoming_call(ui->d.session) : nullptr;
    if (ring) call_intent(ui, ring->channel_id, false);
    return true;
  }

  // Call preview panel / compact call bar controls.
  if (st->preview_collapse.w > 0.0f && ui_in_rect(x, y, st->preview_collapse)) {
    ccord_id target = st->preview_channel != CCORD_ID_NONE ? st->preview_channel : st->bar_channel;
    if (target != CCORD_ID_NONE) {
      if (st->preview_collapsed && st->collapsed_channel == target) {
        st->preview_collapsed = false;
        st->collapsed_channel = CCORD_ID_NONE;
      } else {
        st->preview_collapsed = true;
        st->collapsed_channel = target;
      }
      ui_compute_layout(ui);
      ui->dirty = true;
    }
    return true;
  }
  if (st->preview_stage.w > 0.0f && ui_in_rect(x, y, st->preview_stage)) {
    if (st->preview_channel != CCORD_ID_NONE) {
      ui->stage_channel = st->preview_channel;
      ui->stage_armed = true;
      ui_compute_layout(ui);
      ui->dirty = true;
    }
    return true;
  }
  if (st->preview_cam.w > 0.0f && ui_in_rect(x, y, st->preview_cam)) {
    bool next = !ui->camera_on;
    if (ui->d.session) {
      ccord_error err;
      if (ccord_session_set_voice_camera(ui->d.session, next, &err) != CCORD_OK) {
        ui_notice(ui, "Cannot toggle camera: %s", err.message);
        return true;
      }
    }
    ui->camera_on = next;
    ui_notice(ui, ui->camera_on ? "Camera on" : "Camera off");
    ui->dirty = true;
    return true;
  }
  if (st->preview_screen.w > 0.0f && ui_in_rect(x, y, st->preview_screen)) {
    uc_open_go_live(ui);
    return true;
  }
  if (st->preview_mute.w > 0.0f && ui_in_rect(x, y, st->preview_mute)) {
    uc_toggle_voice_mute(ui);
    return true;
  }
  if (st->preview_deaf.w > 0.0f && ui_in_rect(x, y, st->preview_deaf)) {
    uc_toggle_voice_deafen(ui);
    return true;
  }
  if (st->preview_join.w > 0.0f && ui_in_rect(x, y, st->preview_join)) {
    if (st->preview_channel != CCORD_ID_NONE) call_intent(ui, st->preview_channel, true);
    return true;
  }
  if (st->preview_decline.w > 0.0f && ui_in_rect(x, y, st->preview_decline)) {
    if (st->preview_channel != CCORD_ID_NONE) call_intent(ui, st->preview_channel, false);
    return true;
  }
  if (st->bar_leave.w > 0.0f && ui_in_rect(x, y, st->bar_leave)) {
    if (st->bar_channel != CCORD_ID_NONE) call_intent(ui, st->bar_channel, false);
    return true;
  }

  // Clicking a participant's avatar in the call preview opens their member popover.
  if (st->preview_visible) {
    for (size_t i = 0; i < st->preview_part_count; i++) {
      if (st->preview_parts[i].rect.w > 0.0f && ui_in_rect(x, y, st->preview_parts[i].rect)) {
        ui_open_member_popover(ui, st->preview_parts[i].user_id, x, y, false);
        return true;
      }
    }
  }

  // Click anywhere else on the call bar/preview: on compact bar jump back to the call channel;
  // on expanded preview consume the click so chat text selection never starts through the panel.
  if (st->bar_body.w > 0.0f && ui_in_rect(x, y, st->bar_body)) {
    if (!st->preview_visible && st->bar_channel != CCORD_ID_NONE && ui->d.session) {
      ccord_error err;
      (void)ccord_session_select_channel(ui->d.session, st->bar_channel, &err);
      ui->dirty = true;
    }
    return true;
  }

  if (st->header_btn.w > 0.0f && ui_in_rect(x, y, st->header_btn)) {
    const ccord_channel *ch = ccord_store_channel(ui->d.store, st->header_channel);
    if (ch && ch->guild_id == CCORD_DM_GUILD_ID &&
        st->header_channel == ccord_store_selected_channel(ui->d.store) &&
        (st->header_is_leave || !ui_dm_channel_is_bot(ui, ch))) {
      call_intent(ui, st->header_channel, !st->header_is_leave);
    }
    return true;
  }
  return false;
}

// ---------------------------------------------------------------- header call button

bool ui_dm_channel_is_bot(const ccord_ui *ui, const ccord_channel *ch)
{
  if (!ui || !ch || ch->guild_id != CCORD_DM_GUILD_ID || ui_channel_is_group_dm(ch)) return false;
  const ccord_user *du = ui_dm_recipient(ui, ch);
  return du && du->is_bot;
}

void ui_call_draw_header_button(ccord_ui *ui, ccord_renderer *r, float *hdr_btn_left, float cy, float min_x)
{
  ui_call_state *st = call_state(ui);
  st->header_btn = (ccord_rect){0, 0, 0, 0};
  st->header_channel = CCORD_ID_NONE;
  st->header_is_leave = false;
  const ccord_channel *ch = ui_selected_channel(ui);
  if (!ch || ch->guild_id != CCORD_DM_GUILD_ID) return;
  const ccord_voice_state *v = self_call_voice(ui);
  if (v && v->channel_id != ch->id) return;   // busy in another call: no button (the session would refuse)
  bool in_call = v && v->channel_id == ch->id;
  if (!in_call && ui_dm_channel_is_bot(ui, ch)) return;   // Discord does not expose DM calling for bot accounts
  const ccord_call_state *ring = ui->d.session ? ccord_session_incoming_call(ui->d.session) : nullptr;
  const ccord_call_state *call = ccord_store_call(ui->d.store, ch->id);
  bool active_here = (ring && ring->channel_id == ch->id) || (call && call->active) ||
                     ccord_store_voice_count(ui->d.store, ch->id) > 0;
  const char *lbl = ui->mobile_layout
                      ? (in_call ? "Leave" : (active_here ? "Join" : "Call"))
                      : (in_call ? "Leave Call" : (active_here ? "Join Call" : "Start Call"));
  ccord_text_style bs = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small) - 2.0f,
                                  in_call ? COL(text_secondary) : COL(text_on_brand));
  ccord_vec2 bt = ccord_text_measure(r, lbl, strlen(lbl), &bs, 0.0f);
  float pad = ui->mobile_layout ? 16.0f : 18.0f;
  float bw = bt.x + pad;
  float bh = uis_btn_h_for(ui, 24.0f);
  ccord_rect br = {*hdr_btn_left - bw, cy - bh * 0.5f, bw, bh};
  if (br.x <= min_x) return;
  st->header_btn = br;
  st->header_channel = ch->id;
  st->header_is_leave = in_call;
  bool hov = ui->mouse_in && ui_in_rect(ui->mx, ui->my, br);
  ccord_color bg = in_call ? (hov ? COL(bg_item_hover) : COL(bg_tertiary))
                           : (active_here ? COL(status_online) : COL(brand));
  ccord_draw_rrect(r, br, 4.0f, bg);
  ccord_text_draw(r, lbl, strlen(lbl), br.x + pad * 0.5f, br.y + (br.h - bt.y) * 0.5f, &bs, 0.0f);
  *hdr_btn_left = br.x - 6.0f;
}

// ---------------------------------------------------------------- voice text prompt

void ui_voice_prompt_open(ccord_ui *ui, ui_voice_prompt_kind kind, ccord_id channel_id)
{
  if (!ui || channel_id == CCORD_ID_NONE) return;
  if (ui->modal_kind != UI_MODAL_NONE || ui_dave_modal_active(ui)) return;
  ui_call_state *st = call_state(ui);
  prompt_reset(st);
  st->prompt_kind = kind;
  st->prompt_channel = channel_id;
  size_t max_bytes = kind == UI_VOICE_PROMPT_STATUS ? 2048u : 512u;
  ccord_text_edit_init(&st->prompt_edit, max_bytes);
  st->prompt_edit_init = true;
  const char *cur = nullptr;
  if (kind == UI_VOICE_PROMPT_STATUS) {
    cur = ccord_store_voice_status(ui->d.store, channel_id);
  } else {
    const ccord_stage_instance *si = ccord_store_stage_instance(ui->d.store, channel_id);
    cur = si ? si->topic : nullptr;
  }
  ccord_error err;
  if (cur && cur[0]) (void)ccord_text_edit_insert(&st->prompt_edit, cur, strlen(cur), &err);
  st->prompt_open = true;
  ui->modal_kind = UI_MODAL_EDIT_CHANNEL;   // generic modal routing; intercepted before the legacy code
  ui->dirty = true;
}

bool ui_call_prompt_active(const ccord_ui *ui)
{
  if (!ui || ui->modal_kind != UI_MODAL_EDIT_CHANNEL) return false;
  return call_state(ui)->prompt_open;
}

static void prompt_close(ccord_ui *ui)
{
  ui_call_state *st = call_state(ui);
  prompt_reset(st);
  if (ui->modal_kind == UI_MODAL_EDIT_CHANNEL) ui->modal_kind = UI_MODAL_NONE;
  ui->dirty = true;
}

static void prompt_submit(ccord_ui *ui)
{
  ui_call_state *st = call_state(ui);
  const char *text = ccord_text_edit_cstr(&st->prompt_edit);
  ccord_admin_request req;
  ccord_error err;
  ccord_status rc;
  if (st->prompt_kind == UI_VOICE_PROMPT_STATUS) {
    rc = ccord_admin_set_voice_status(&req, st->prompt_channel, text, &err);
  } else {
    rc = ccord_admin_stage_topic(&req, st->prompt_channel, text, nullptr, &err);
  }
  if (rc != CCORD_OK) {
    ui_notice(ui, "%s", err.message);
    return;   // keep the prompt open so the text can be fixed
  }
  ui_admin_submit(ui, &req);   // nothing changes locally until Discord answers
  prompt_close(ui);
}

void ui_call_prompt_draw(ccord_ui *ui, ccord_renderer *r)
{
  if (!ui_call_prompt_active(ui)) return;
  ui_call_state *st = call_state(ui);
  bool is_status = st->prompt_kind == UI_VOICE_PROMPT_STATUS;
  ui_popup_begin(ui, r, "voiceprompt", 0, UI_MODAL_MS, 10.0f);
  ccord_draw_rect(r, (ccord_rect){0, 0, ui->win_w, ui->win_h}, COL(overlay));
  ccord_rect m = uis_modal_box(ui, 480.0f, 190.0f);
  st->prompt_box = m;
  ccord_draw_rrect(r, (ccord_rect){m.x - 1.0f, m.y - 1.0f, m.w + 2.0f, m.h + 2.0f}, 9.0f, COL(border_subtle));
  ccord_draw_rrect(r, m, 8.0f, COL(bg_secondary));
  const char *title = is_status ? "Set Voice Status" : "Edit Stage Topic";
  ccord_text_style ts = ui_style(ui, CCORD_FONT_BOLD, M(font_size_large), COL(text_header));
  ccord_text_draw(r, title, strlen(title), m.x + 20.0f, m.y + 18.0f, &ts, 0.0f);
  ccord_text_style hs = ui_style(ui, CCORD_FONT_REGULAR, M(font_size_small) - 1.0f, COL(text_muted));
  const char *hint = is_status ? "Shown to everyone in the voice channel (max 500 characters)."
                               : "The stage topic (max 120 characters). Empty clears it.";
  ccord_text_draw(r, hint, strlen(hint), m.x + 20.0f, m.y + 46.0f, &hs, m.w - 40.0f);
  st->prompt_input = (ccord_rect){m.x + 20.0f, m.y + 72.0f, m.w - 40.0f, 38.0f};
  ccord_draw_rrect(r, (ccord_rect){st->prompt_input.x - 1.0f, st->prompt_input.y - 1.0f,
                                   st->prompt_input.w + 2.0f, st->prompt_input.h + 2.0f}, 6.0f, COL(brand));
  ccord_draw_rrect(r, st->prompt_input, 5.0f, COL(bg_input));
  const char *val = ccord_text_edit_cstr(&st->prompt_edit);
  ccord_text_style vs = ui_style(ui, CCORD_FONT_REGULAR, M(font_size_base),
                                  val[0] ? COL(text_normal) : COL(text_placeholder));
  float vlh = ui_line_h(ui, vs.size);
  const char *dv = val[0] ? val : (is_status ? "What's happening in voice?" : "Stage topic");
  ccord_text_draw_ellipsis(r, dv, strlen(dv), st->prompt_input.x + 10.0f,
                           st->prompt_input.y + (st->prompt_input.h - vlh) * 0.5f, st->prompt_input.w - 20.0f, &vs);
  if (ui->caret_on) {
    ccord_vec2 csz = ccord_text_measure(r, val, st->prompt_edit.caret, &vs, 0.0f);
    float caretx = fminf(st->prompt_input.x + 10.0f + csz.x, st->prompt_input.x + st->prompt_input.w - 8.0f);
    ccord_draw_rect(r, (ccord_rect){caretx, st->prompt_input.y + (st->prompt_input.h - vlh) * 0.5f, 1.5f, vlh},
                    COL(text_normal));
  }
  float pbh = uis_btn_h_for(ui, 30.0f);
  float py = m.y + m.h - (ui->mobile_layout ? 52.0f : 48.0f);
  st->prompt_cancel = (ccord_rect){m.x + m.w - 196.0f, py, 84.0f, pbh};
  st->prompt_ok = (ccord_rect){m.x + m.w - 104.0f, py, 84.0f, pbh};
  ccord_draw_rrect(r, st->prompt_cancel, 4.0f, COL(bg_tertiary));
  ccord_draw_rrect(r, st->prompt_ok, 4.0f, COL(brand));
  ccord_text_style cs = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small), COL(text_secondary));
  ccord_text_style os = ui_style(ui, CCORD_FONT_BOLD, M(font_size_small), COL(text_on_brand));
  ccord_vec2 ct = ccord_text_measure(r, "Cancel", 6, &cs, 0.0f);
  ccord_vec2 ot = ccord_text_measure(r, "Save", 4, &os, 0.0f);
  ccord_text_draw(r, "Cancel", 6, st->prompt_cancel.x + (st->prompt_cancel.w - ct.x) * 0.5f,
                  st->prompt_cancel.y + (st->prompt_cancel.h - ct.y) * 0.5f, &cs, 0.0f);
  ccord_text_draw(r, "Save", 4, st->prompt_ok.x + (st->prompt_ok.w - ot.x) * 0.5f,
                  st->prompt_ok.y + (st->prompt_ok.h - ot.y) * 0.5f, &os, 0.0f);
  ui_popup_end(r);
}

bool ui_call_prompt_handle(ccord_ui *ui, const ccord_input_event *ev)
{
  if (!ui_call_prompt_active(ui) || !ev) return false;
  ui_call_state *st = call_state(ui);
  if (ev->type == CCORD_IN_KEY_DOWN) {
    bool ctrl = (ev->mods & (CCORD_MOD_CTRL | CCORD_MOD_SUPER)) != 0;
    bool shift = (ev->mods & CCORD_MOD_SHIFT) != 0;
    switch (ev->key) {
      case CCORD_KEY_ESCAPE: prompt_close(ui); return true;
      case CCORD_KEY_RETURN: prompt_submit(ui); return true;
      case CCORD_KEY_BACKSPACE:
        if (ctrl) ccord_text_edit_backspace_word(&st->prompt_edit);
        else ccord_text_edit_backspace(&st->prompt_edit);
        break;
      case CCORD_KEY_DELETE:
        if (ctrl) ccord_text_edit_delete_word(&st->prompt_edit);
        else ccord_text_edit_delete(&st->prompt_edit);
        break;
      case CCORD_KEY_LEFT: ccord_text_edit_move(&st->prompt_edit, ctrl ? -3 : -1, shift); break;
      case CCORD_KEY_RIGHT: ccord_text_edit_move(&st->prompt_edit, ctrl ? 3 : 1, shift); break;
      case CCORD_KEY_HOME: ccord_text_edit_move(&st->prompt_edit, -2, shift); break;
      case CCORD_KEY_END: ccord_text_edit_move(&st->prompt_edit, 2, shift); break;
      case CCORD_KEY_A: if (ctrl) ccord_text_edit_select_all(&st->prompt_edit); break;
      default: break;
    }
    ui->dirty = true;
    return true;
  }
  if (ev->type == CCORD_IN_TEXT) {
    size_t n = strnlen(ev->text, sizeof ev->text);
    ccord_error err;
    if (ccord_text_edit_insert(&st->prompt_edit, ev->text, n, &err) != CCORD_OK) ui_notice(ui, "%s", err.message);
    ui->dirty = true;
    return true;
  }
  if (ev->type == CCORD_IN_MOUSE_DOWN && ev->button == 1) {
    if (st->prompt_ok.w > 0.0f && ui_in_rect(ev->x, ev->y, st->prompt_ok)) {
      prompt_submit(ui);
      return true;
    }
    if (st->prompt_cancel.w > 0.0f && ui_in_rect(ev->x, ev->y, st->prompt_cancel)) {
      prompt_close(ui);
      return true;
    }
    if (st->prompt_box.w > 0.0f && !ui_in_rect(ev->x, ev->y, st->prompt_box)) prompt_close(ui);
    return true;
  }
  return true;   // modal: swallow everything else (wheel, move, other buttons)
}

// ---------------------------------------------------------------- introspection

static void call_fill_debug(const ccord_ui *ui, ui_voice_surfaces_debug *out)
{
  const ui_call_state *st = call_state(ui);
  out->ring_visible = st->ring_accept.w > 0.0f;
  out->ring_accept = st->ring_accept;
  out->ring_decline = st->ring_decline;
  out->call_bar_visible = st->bar_channel != CCORD_ID_NONE && st->bar_body.w > 0.0f;
  out->call_bar_channel = st->bar_channel;
  out->call_bar_leave = st->bar_leave;
  out->call_preview_visible = st->preview_visible;
  out->call_preview_channel = st->preview_channel;
  out->call_preview_rect = st->preview_rect;
  out->call_preview_mute = st->preview_mute;
  out->call_preview_deaf = st->preview_deaf;
  out->call_preview_cam = st->preview_cam;
  out->call_preview_screen = st->preview_screen;
  out->call_preview_join = st->preview_join;
  out->call_preview_decline = st->preview_decline;
  out->call_preview_collapse = st->preview_collapse;
  out->call_preview_stage = st->preview_stage;
  out->call_preview_participant_count = st->preview_part_count;
  for (size_t i = 0; i < st->preview_part_count && i < UI_CALL_PREVIEW_MAX; i++) {
    out->call_preview_participants[i].user_id = st->preview_parts[i].user_id;
    out->call_preview_participants[i].rect = st->preview_parts[i].rect;
    out->call_preview_participants[i].connected = st->preview_parts[i].connected;
    out->call_preview_participants[i].ringing = st->preview_parts[i].ringing;
    out->call_preview_participants[i].speaking = st->preview_parts[i].speaking;
    out->call_preview_participants[i].muted = st->preview_parts[i].muted;
    out->call_preview_participants[i].deafened = st->preview_parts[i].deafened;
  }
  out->header_call_visible = st->header_btn.w > 0.0f;
  out->header_call = st->header_btn;
  out->prompt_open = st->prompt_open;
  out->prompt_kind = st->prompt_kind;
  out->prompt_channel = st->prompt_channel;
  out->prompt_input = st->prompt_input;
  out->prompt_ok = st->prompt_ok;
  out->prompt_cancel = st->prompt_cancel;
  out->prompt_text[0] = '\0';
  if (st->prompt_open && st->prompt_edit_init) {
    snprintf(out->prompt_text, sizeof out->prompt_text, "%s", ccord_text_edit_cstr(&st->prompt_edit));
  }
}

void ui_voice_surfaces_get_debug(const ccord_ui *ui, ui_voice_surfaces_debug *out)
{
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!ui) return;
  call_fill_debug(ui, out);
  ui_dave_get_debug(ui, out);
  ui_stage_get_debug(ui, &out->stage);
}

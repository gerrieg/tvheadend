/*
 *  Unit tests for EPG metadata_locked, epnum_mask, genre update marking,
 *  serialization/cloning, and EIT locked / auto-unlock / running-state logic.
 *
 *  Compile and run against an existing build.linux/ tree:
 *
 *    objcopy --redefine-sym main=tvh_main build.linux/src/main.o /tmp/tvh_main.o
 *    OBJS=$(find build.linux/src -name '*.o' \
 *             ! -path 'build.linux/src/main.o' \
 *             ! -path 'build.linux/src/epggrab/module/eit.o')
 *    gcc -O2 -g -fms-extensions -funsigned-char -fno-strict-aliasing \
 *        -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -D_GNU_LIBICONV \
 *        -Ibuild.linux -Isrc -I. \
 *        support/epg_lock_unit_test.c /tmp/tvh_main.o $OBJS \
 *        build.linux/build.o build.linux/timestamp.o \
 *        -ldvbcsa -lssl -lcrypto -lz -lpcre2-8 -luriparser \
 *        -lavahi-common -lavahi-client -ldbus-1 -ldl -lpthread -lm -lrt -liconv \
 *        -o /tmp/epg_lock_unit_test
 *    /tmp/epg_lock_unit_test
 *    rm -f /tmp/tvh_main.o /tmp/epg_lock_unit_test
 *
 *  (Adjust optional libraries to match your .config.mk.)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Include eit.c directly to call static _eit_process_event_one(). */
#include "epggrab/module/eit.c"

extern tvh_mutex_t mtimer_lock;
extern tvh_mutex_t gtimer_lock;

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); \
  } \
} while (0)

static void
encode_dvb_event_header ( uint8_t buf[12], uint16_t eid, time_t start,
                          int duration_sec, uint8_t running )
{
  struct tm tm;
  int y, m, d, l, mjd;
  int dur_h, dur_m, dur_s;

  gmtime_r(&start, &tm);
  y = tm.tm_year;
  m = tm.tm_mon + 1;
  d = tm.tm_mday;
  l = (m == 1 || m == 2) ? 1 : 0;
  mjd = 14956 + d + (int)((y - l) * 365.25) + (int)((m + 1 + l * 12) * 30.6001);

  buf[0] = (eid >> 8) & 0xff;
  buf[1] = eid & 0xff;
  buf[2] = (mjd >> 8) & 0xff;
  buf[3] = mjd & 0xff;
  buf[4] = ((tm.tm_hour / 10) << 4) | (tm.tm_hour % 10);
  buf[5] = ((tm.tm_min / 10) << 4) | (tm.tm_min % 10);
  buf[6] = ((tm.tm_sec / 10) << 4) | (tm.tm_sec % 10);

  dur_h = duration_sec / 3600;
  dur_m = (duration_sec % 3600) / 60;
  dur_s = duration_sec % 60;
  buf[7] = ((dur_h / 10) << 4) | (dur_h % 10);
  buf[8] = ((dur_m / 10) << 4) | (dur_m % 10);
  buf[9] = ((dur_s / 10) << 4) | (dur_s % 10);
  buf[10] = (running & 0x07) << 5;
  buf[11] = 0;

  CHECK(dvb_convert_date(&buf[2], 0) == start);
}

static channel_t *
make_test_channel ( const char *name )
{
  channel_t *ch = tvh_calloc(1, sizeof(*ch));
  ch->ch_name = tvh_strdup(name);
  RB_INIT(&ch->ch_epg_schedule);
  LIST_INIT(&ch->ch_dvrs);
  return ch;
}

static void
clear_channel_schedule ( channel_t *ch )
{
  epg_channel_unlink(ch);
  epg_updated();
}

static epg_broadcast_t *
create_broadcast ( channel_t *ch, epggrab_module_t *mod,
                   time_t start, time_t stop, uint16_t eid )
{
  int save = 0;
  epg_changes_t changes = 0;
  epg_broadcast_t *ebc;

  ebc = epg_broadcast_find_by_time(ch, mod, start, stop, 1, &save, &changes);
  CHECK(ebc != NULL);
  save |= epg_broadcast_set_dvb_eid(ebc, eid, &changes);
  (void)save;
  return ebc;
}

static void
enrich_broadcast_sample ( epg_broadcast_t *ebc )
{
  epg_changes_t changes = 0;
  int save = 0;
  lang_str_t *title = lang_str_create2("Enriched Title", "eng");
  lang_str_t *desc = lang_str_create2("Enriched Description", "eng");
  htsmsg_t *credits = htsmsg_create_map();

  htsmsg_add_str(credits, "Alice", "actor");
  save |= epg_broadcast_set_title(ebc, title, &changes);
  save |= epg_broadcast_set_description(ebc, desc, &changes);
  save |= epg_broadcast_set_image(ebc, "https://example.com/poster.jpg", &changes);
  save |= epg_broadcast_set_credits(ebc, credits, &changes);
  save |= epg_broadcast_set_metadata_locked(ebc, 1);
  CHECK(save);

  lang_str_destroy(title);
  lang_str_destroy(desc);
  htsmsg_destroy(credits);
  epg_updated();
}

static void
test_epnum_mask ( epggrab_module_t *mod )
{
  channel_t *ch = make_test_channel("epnum");
  time_t now = gclk();
  epg_broadcast_t *ebc = create_broadcast(ch, mod, now + 3600, now + 7200, 100);
  epg_episode_num_t num;
  epg_changes_t changes = 0;
  int save;

  memset(&num, 0, sizeof(num));
  num.s_num = 3;
  num.e_num = 7;
  num.text = (char *)"S03E07";
  save = epg_broadcast_set_epnum_mask(
      ebc, &num,
      EPG_CHANGED_EPSER_NUM | EPG_CHANGED_EPNUM_NUM | EPG_CHANGED_EPTEXT,
      &changes);
  CHECK(save);
  CHECK(ebc->epnum.s_num == 3);
  CHECK(ebc->epnum.e_num == 7);
  CHECK(ebc->epnum.text && strcmp(ebc->epnum.text, "S03E07") == 0);

  /* Clear only s_num and text; e_num must stay untouched */
  memset(&num, 0, sizeof(num));
  num.s_num = 0;
  num.text = (char *)"";
  save = epg_broadcast_set_epnum_mask(
      ebc, &num, EPG_CHANGED_EPSER_NUM | EPG_CHANGED_EPTEXT, &changes);
  CHECK(save);
  CHECK(ebc->epnum.s_num == 0);
  CHECK(ebc->epnum.e_num == 7);
  CHECK(ebc->epnum.text == NULL);

  /* Unchanged clear returns 0 */
  save = epg_broadcast_set_epnum_mask(
      ebc, &num, EPG_CHANGED_EPSER_NUM | EPG_CHANGED_EPTEXT, &changes);
  CHECK(save == 0);

  clear_channel_schedule(ch);
  free(ch->ch_name);
  free(ch);
  printf("[PASS] test_epnum_mask\n");
}

static void
test_genre_marks_updated ( epggrab_module_t *mod )
{
  channel_t *ch = make_test_channel("genre");
  time_t now = gclk();
  epg_broadcast_t *ebc = create_broadcast(ch, mod, now + 3600, now + 7200, 101);
  epg_genre_list_t *egl = tvh_calloc(1, sizeof(*egl));
  epg_changes_t changes = 0;
  int save;

  epg_updated();
  CHECK(ebc->_updated == 0);

  epg_genre_list_add_by_eit(egl, 0x10);
  save = epg_broadcast_set_genre(ebc, egl, &changes);
  CHECK(save == 1);
  CHECK(ebc->_updated == 1);

  epg_updated();
  CHECK(ebc->_updated == 0);

  /* Identical replay must not mark updated */
  save = epg_broadcast_set_genre(ebc, egl, &changes);
  CHECK(save == 0);
  CHECK(ebc->_updated == 0);

  /* Clearing marks updated */
  save = epg_broadcast_set_genre(ebc, NULL, &changes);
  CHECK(save == 1);
  CHECK(ebc->_updated == 1);

  epg_genre_list_destroy(egl);
  clear_channel_schedule(ch);
  free(ch->ch_name);
  free(ch);
  printf("[PASS] test_genre_marks_updated\n");
}

static void
test_clone_and_serialize_mlock ( epggrab_module_t *mod )
{
  channel_t *ch1 = make_test_channel("clone1");
  channel_t *ch2 = make_test_channel("clone2");
  time_t now = gclk();
  time_t start = now + 3600;
  time_t stop = start + 3600;
  epg_broadcast_t *src, *dst, *src_unlocked, *dst_unlocked;
  htsmsg_t *m;
  uint32_t u32 = 0;
  int save = 0;

  /* Clone preserves metadata_locked = 1 */
  src = create_broadcast(ch1, mod, start, stop, 200);
  enrich_broadcast_sample(src);
  dst = epg_broadcast_clone(ch2, src, &save);
  CHECK(dst != NULL);
  CHECK(dst->metadata_locked == 1);

  /* Serialize writes "mlock": 1 when locked */
  m = epg_broadcast_serialize(src);
  CHECK(m != NULL);
  CHECK(htsmsg_get_u32(m, "mlock", &u32) == 0 && u32 == 1);
  htsmsg_destroy(m);

  /* Serialize omits "mlock" when unlocked, and clone preserves 0 */
  save = epg_broadcast_set_metadata_locked(src, 0);
  CHECK(save == 1 && src->metadata_locked == 0);
  m = epg_broadcast_serialize(src);
  CHECK(m != NULL);
  CHECK(htsmsg_get_u32(m, "mlock", &u32) != 0);
  htsmsg_destroy(m);

  src_unlocked = create_broadcast(ch1, mod, start + 7200, stop + 7200, 201);
  CHECK(src_unlocked->metadata_locked == 0);
  dst_unlocked = epg_broadcast_clone(ch2, src_unlocked, &save);
  CHECK(dst_unlocked != NULL);
  CHECK(dst_unlocked->metadata_locked == 0);

  clear_channel_schedule(ch1);
  clear_channel_schedule(ch2);
  free(ch1->ch_name);
  free(ch2->ch_name);
  free(ch1);
  free(ch2);
  printf("[PASS] test_clone_and_serialize_mlock\n");
}

static void
test_eit_locked_preserves_metadata_and_updates_stop ( eit_module_t *mod )
{
  channel_t *ch = make_test_channel("eit_stop");
  mpegts_service_t svc;
  eit_event_t ev;
  uint8_t buf[12];
  time_t start = ((gclk() / 60) * 60) + 3600;
  time_t orig_stop = start + 1800;
  time_t new_stop = start + 3600;
  epg_broadcast_t *ebc;
  int save = 0;

  memset(&svc, 0, sizeof(svc));
  svc.s_dvb_svcname = (char *)"TestSvc";
  memset(&ev, 0, sizeof(ev));
  ev.title = lang_str_create2("New EIT Title", "ger");
  ev.desc = lang_str_create2("New EIT Desc", "ger");

  ebc = create_broadcast(ch, (epggrab_module_t *)mod, start, orig_stop, 1001);
  enrich_broadcast_sample(ebc);

  encode_dvb_event_header(buf, 1001, start, (int)(new_stop - start), 0);
  _eit_process_event_one((epggrab_module_t *)mod, 0x50, 0, &svc, ch, &ev,
                         buf, sizeof(buf), 0, &save);

  CHECK(ebc->stop == new_stop);
  CHECK(ebc->metadata_locked == 1);
  CHECK(ebc->dvb_eid == 1001);
  CHECK(strcmp(epg_broadcast_get_title(ebc, "eng"), "Enriched Title") == 0);
  CHECK(strcmp(epg_broadcast_get_description(ebc, "eng"), "Enriched Description") == 0);
  CHECK(ebc->image && strcmp(ebc->image, "https://example.com/poster.jpg") == 0);
  CHECK(ebc->credits != NULL);

  lang_str_destroy(ev.title);
  lang_str_destroy(ev.desc);
  clear_channel_schedule(ch);
  free(ch->ch_name);
  free(ch);
  printf("[PASS] test_eit_locked_preserves_metadata_and_updates_stop\n");
}

static void
test_eit_locked_running_status_pf ( eit_module_t *mod )
{
  channel_t *ch = make_test_channel("eit_pf");
  mpegts_service_t svc;
  eit_event_t ev;
  uint8_t buf[12];
  time_t start = ((gclk() / 60) * 60) + 3600;
  time_t stop = start + 3600;
  epg_broadcast_t *ebc;
  int save = 0;

  memset(&svc, 0, sizeof(svc));
  svc.s_dvb_svcname = (char *)"TestSvc";
  memset(&ev, 0, sizeof(ev));
  ev.title = lang_str_create2("PF Title", "ger");

  ebc = create_broadcast(ch, (epggrab_module_t *)mod, start, stop, 1002);
  enrich_broadcast_sample(ebc);
  CHECK(ebc->update_running == EPG_RUNNING_NOTSET);

  /* tableid 0x4e, sect 0, running = 4 (EPG_RUNNING_NOW) */
  encode_dvb_event_header(buf, 1002, start, (int)(stop - start), 4);
  _eit_process_event_one((epggrab_module_t *)mod, 0x4e, 0, &svc, ch, &ev,
                         buf, sizeof(buf), 0, &save);

  CHECK(save == 1);
  CHECK(ebc->metadata_locked == 1);
  CHECK(ebc->update_running == EPG_RUNNING_NOW);
  CHECK(strcmp(epg_broadcast_get_title(ebc, "eng"), "Enriched Title") == 0);
  CHECK(ebc->image != NULL);

  lang_str_destroy(ev.title);
  clear_channel_schedule(ch);
  free(ch->ch_name);
  free(ch);
  printf("[PASS] test_eit_locked_running_status_pf\n");
}

static void
test_eit_locked_dvb_eid_change_auto_unlocks ( eit_module_t *mod )
{
  channel_t *ch = make_test_channel("eit_unlock");
  mpegts_service_t svc;
  eit_event_t ev;
  uint8_t buf[12];
  time_t start = ((gclk() / 60) * 60) + 3600;
  time_t stop = start + 1800;
  epg_broadcast_t *ebc;
  int save = 0;

  memset(&svc, 0, sizeof(svc));
  svc.s_dvb_svcname = (char *)"TestSvc";
  memset(&ev, 0, sizeof(ev));
  ev.title = lang_str_create2("Brennpunkt", "ger");
  ev.desc = lang_str_create2("Sondersendung", "ger");

  ebc = create_broadcast(ch, (epggrab_module_t *)mod, start, stop, 1001);
  enrich_broadcast_sample(ebc);
  CHECK(ebc->metadata_locked == 1);
  CHECK(ebc->image != NULL);
  CHECK(ebc->credits != NULL);

  /* Same start time, DIFFERENT dvb_eid (1001 -> 2002) */
  encode_dvb_event_header(buf, 2002, start, (int)(stop - start), 0);
  _eit_process_event_one((epggrab_module_t *)mod, 0x50, 0, &svc, ch, &ev,
                         buf, sizeof(buf), 0, &save);

  CHECK(ebc->metadata_locked == 0);
  CHECK(ebc->dvb_eid == 2002);
  CHECK(strcmp(epg_broadcast_get_title(ebc, "ger"), "Brennpunkt") == 0);
  CHECK(strcmp(epg_broadcast_get_description(ebc, "ger"), "Sondersendung") == 0);
  /* epg_broadcast_change_finish(..., 0) cleared old enriched image/credits */
  CHECK(ebc->image == NULL);
  CHECK(ebc->credits == NULL);

  lang_str_destroy(ev.title);
  lang_str_destroy(ev.desc);
  clear_channel_schedule(ch);
  free(ch->ch_name);
  free(ch);
  printf("[PASS] test_eit_locked_dvb_eid_change_auto_unlocks\n");
}

int
main ( void )
{
  eit_module_t mod;

  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);

  memset(&mod, 0, sizeof(mod));
  mod.id = (char *)"eit";
  mod.priority = 1;
  mod.enabled = 1;
  mod.short_target = 1;

  tvh_mutex_init(&fork_lock, NULL);
  tvh_mutex_init(&global_lock, NULL);
  tvh_mutex_init(&mtimer_lock, NULL);
  tvh_mutex_init(&gtimer_lock, NULL);
  tvh_mutex_init(&tasklet_lock, NULL);
  tvh_mutex_init(&atomic_lock, NULL);
  __gdispatch_clock = time(NULL);
  tvh_mutex_lock(&global_lock);

  test_epnum_mask((epggrab_module_t *)&mod);
  test_genre_marks_updated((epggrab_module_t *)&mod);
  test_clone_and_serialize_mlock((epggrab_module_t *)&mod);
  test_eit_locked_preserves_metadata_and_updates_stop(&mod);
  test_eit_locked_running_status_pf(&mod);
  test_eit_locked_dvb_eid_change_auto_unlocks(&mod);

  tvh_mutex_unlock(&global_lock);
  printf("All 6 epg_lock_unit_test cases passed.\n");
  return 0;
}

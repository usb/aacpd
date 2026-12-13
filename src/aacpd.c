// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Boban Spiroski <boban.spiroski@nocte.org>
/*
 * aacpd: a small AirPods daemon for Linux (BlueZ + GNOME).
 *
 *  1. In-ear auto-pause: when a bud leaves the ear, pause every MPRIS player
 *     that is playing; when both buds are back in, resume only the players
 *     that aacpd itself paused.
 *  2. Battery: publish the charge level to BlueZ (org.bluez.BatteryProvider1),
 *     so that UPower and GNOME show it in Settings → Power and in the
 *     Bluetooth menu.
 *
 * It talks to the AirPods over Apple's AACP protocol (L2CAP PSM 0x1001), as
 * documented by the LibrePods project. It only connects when BlueZ already
 * reports the device as connected, so it never pulls the AirPods away from
 * other devices.
 *
 * Usage: aacpd <MAC> [adapter-path]   (default /org/bluez/hci0)
 * Building: see README.md
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

/* L2CAP definitions, declared here to avoid a build dependency on the BlueZ headers. */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_L2CAP 0
#define BDADDR_BREDR 0x00

typedef struct
{
  uint8_t b[6];
} __attribute__((packed)) bdaddr_t;

struct sockaddr_l2
{
  sa_family_t    l2_family;
  unsigned short l2_psm;
  bdaddr_t       l2_bdaddr;
  unsigned short l2_cid;
  uint8_t        l2_bdaddr_type;
};

#define AACP_PSM 0x1001
static const uint8_t HDR[4] = { 0x04, 0x00, 0x04, 0x00 };
static const uint8_t PKT_HANDSHAKE[16] = { 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x02, 0x00 };
static const uint8_t PKT_NOTIFY[10] = { 0x04, 0x00, 0x04, 0x00, 0x0f, 0x00, 0xff, 0xff, 0xff, 0xff };

#define OP_BATTERY 0x04
#define OP_EAR     0x06

#define COMP_RIGHT 0x02
#define COMP_LEFT  0x04
#define COMP_CASE  0x08

#define BST_CHARGING     1
#define BST_NOT_CHARGING 2
#define BST_DISCONNECTED 4
#define BST_OPTIMIZED    5   /* "optimized charging" */

#define EAR_IN   0
#define EAR_OUT  1
#define EAR_CASE 2

#define PROVIDER_ROOT "/org/aacpd"
#define MPRIS_PREFIX  "org.mpris.MediaPlayer2."
#define MAX_PAUSED    8

#define SEC 1000000ULL

struct bud
{
  int level;
  int status;
  bool known;
};

static struct
{
  sd_event *ev;
  sd_bus *sys, *user;

  char mac[18];
  bdaddr_t addr;
  char adapter_path[64];
  char dev_path[96];
  char bat_path[96];

  bool dev_connected;
  int fd;
  bool established;
  sd_event_source *io, *timer;

  struct bud left, right, kase;
  int shown_pct;                 /* -1 = not published */
  sd_bus_slot *bat_slot;

  bool have_ear;
  int ear_p, ear_s;
  char *paused[MAX_PAUSED];
  int npaused;
} S = { .fd = -1, .shown_pct = -1 };

#define LOG(...) do { fprintf (stderr, __VA_ARGS__); fputc ('\n', stderr); } while (0)

static bool
player_status_is (const char *name, const char *want)
{
  sd_bus_error err = SD_BUS_ERROR_NULL;
  char *st = NULL;
  bool ok = false;

  if (sd_bus_get_property_string (S.user, name, "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player", "PlaybackStatus", &err, &st) >= 0)
    ok = st && strcmp (st, want) == 0;
  free (st);
  sd_bus_error_free (&err);
  return ok;
}

static void
player_call (const char *name, const char *method)
{
  sd_bus_error err = SD_BUS_ERROR_NULL;
  int r = sd_bus_call_method (S.user, name, "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player", method, &err, NULL, "");

  if (r < 0)
    LOG ("mpris: %s on %s failed: %s", method, name, err.message ? err.message : strerror (-r));
  else
    LOG ("mpris: %s → %s", method, name);
  sd_bus_error_free (&err);
}

static void
forget_paused (void)
{
  for (int i = 0; i < S.npaused; i++)
    free (S.paused[i]);
  S.npaused = 0;
}

static void
pause_all_playing (void)
{
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *reply = NULL;
  const char *name;
  int r;

  r = sd_bus_call_method (S.user, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ListNames", &err, &reply, "");
  if (r < 0)
    {
      LOG ("mpris: ListNames failed: %s", err.message ? err.message : strerror (-r));
      goto out;
    }
  if (sd_bus_message_enter_container (reply, 'a', "s") < 0)
    goto out;
  while (sd_bus_message_read (reply, "s", &name) > 0)
    {
      if (strncmp (name, MPRIS_PREFIX, strlen (MPRIS_PREFIX)) != 0)
        continue;
      if (!player_status_is (name, "Playing"))
        continue;
      player_call (name, "Pause");
      if (S.npaused < MAX_PAUSED)
        S.paused[S.npaused++] = strdup (name);
    }
out:
  sd_bus_message_unref (reply);
  sd_bus_error_free (&err);
}

static void
resume_ours (void)
{
  for (int i = 0; i < S.npaused; i++)
    if (S.paused[i] && player_status_is (S.paused[i], "Paused"))
      player_call (S.paused[i], "Play");
  forget_paused ();
}

static const char *
ear_name (int v)
{
  switch (v)
    {
    case EAR_IN:
      return "in ear";
    case EAR_OUT:
      return "out";
    case EAR_CASE:
      return "in case";
    default:
      return "?";
    }
}

static void
on_ear (int p, int s)
{
  bool first = !S.have_ear;
  bool was_in = S.have_ear && S.ear_p == EAR_IN && S.ear_s == EAR_IN;
  bool now_in = p == EAR_IN && s == EAR_IN;

  if (S.have_ear && p == S.ear_p && s == S.ear_s)
    return;
  S.have_ear = true;
  S.ear_p = p;
  S.ear_s = s;
  LOG ("in-ear: primary=%s secondary=%s", ear_name (p), ear_name (s));

  if (first)
    return;
  if (was_in && !now_in)
    pause_all_playing ();
  else if (!was_in && now_in)
    resume_ours ();
  else if (p == EAR_CASE && s == EAR_CASE)
    forget_paused ();        /* put away: do not resume later */
}

static int
prop_percentage (sd_bus *b, const char *p, const char *i, const char *n, sd_bus_message *reply, void *ud, sd_bus_error *e)
{
  return sd_bus_message_append (reply, "y", (uint8_t) (S.shown_pct < 0 ? 0 : S.shown_pct));
}

static int
prop_device (sd_bus *b, const char *p, const char *i, const char *n, sd_bus_message *reply, void *ud, sd_bus_error *e)
{
  return sd_bus_message_append (reply, "o", S.dev_path);
}

static int
prop_source (sd_bus *b, const char *p, const char *i, const char *n, sd_bus_message *reply, void *ud, sd_bus_error *e)
{
  return sd_bus_message_append (reply, "s", "aacpd (AACP)");
}

static const sd_bus_vtable battery_vtable[] = {
  SD_BUS_VTABLE_START (0),
  SD_BUS_PROPERTY ("Percentage", "y", prop_percentage, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
  SD_BUS_PROPERTY ("Device", "o", prop_device, 0, SD_BUS_VTABLE_PROPERTY_CONST),
  SD_BUS_PROPERTY ("Source", "s", prop_source, 0, SD_BUS_VTABLE_PROPERTY_CONST),
  SD_BUS_VTABLE_END
};

static void
battery_hide (void)
{
  if (!S.bat_slot)
    return;
  sd_bus_emit_object_removed (S.sys, S.bat_path);
  S.bat_slot = sd_bus_slot_unref (S.bat_slot);
  S.shown_pct = -1;
  LOG ("battery: removed");
}

static void
battery_show (int pct)
{
  if (S.bat_slot && pct == S.shown_pct)
    return;
  S.shown_pct = pct;
  if (!S.bat_slot)
    {
      int r = sd_bus_add_object_vtable (S.sys, &S.bat_slot, S.bat_path, "org.bluez.BatteryProvider1", battery_vtable, NULL);

      if (r < 0)
        {
          LOG ("battery: cannot export D-Bus object: %s", strerror (-r));
          S.shown_pct = -1;
          return;
        }
      sd_bus_emit_object_added (S.sys, S.bat_path);
    }
  else
    {
      sd_bus_emit_properties_changed (S.sys, S.bat_path, "org.bluez.BatteryProvider1", "Percentage", NULL);
    }
  LOG ("battery: published %d%%", pct);
}

static bool
bud_charging (const struct bud *b)
{
  return b->status == BST_CHARGING || b->status == BST_OPTIMIZED;
}

static bool
bud_usable (const struct bud *b)
{
  return b->known && b->status != BST_DISCONNECTED && b->level <= 100;
}

/* Published value: the lowest of the buds in use (not charging);
 * if both are charging, the lowest of the buds present. */
static void
battery_recompute (void)
{
  const struct bud *buds[2] = { &S.left, &S.right };
  int pct = -1;

  for (int pass = 0; pass < 2 && pct < 0; pass++)
    for (int i = 0; i < 2; i++)
      {
        const struct bud *b = buds[i];

        if (!bud_usable (b))
          continue;
        if (pass == 0 && bud_charging (b))
          continue;
        if (pct < 0 || b->level < pct)
          pct = b->level;
      }

  if (pct < 0)
    battery_hide ();
  else
    battery_show (pct);
}

static void
fmt_bud (char *buf, size_t n, const struct bud *b)
{
  if (!bud_usable (b))
    snprintf (buf, n, "n/a");
  else
    snprintf (buf, n, "%d%%%s", b->level, bud_charging (b) ? " (charging)" : "");
}

static void
on_battery (const uint8_t *d, size_t n)
{
  char l[32], r[32], c[32];
  int count = d[6];

  for (int i = 0; i < count; i++)
    {
      size_t o = 7 + (size_t) i * 5;
      struct bud *b;

      if (o + 5 > n)
        break;
      switch (d[o])
        {
        case COMP_LEFT:
          b = &S.left;
          break;
        case COMP_RIGHT:
          b = &S.right;
          break;
        case COMP_CASE:
          b = &S.kase;
          break;
        default:
          continue;
        }
      b->level = d[o + 2];
      b->status = d[o + 3];
      b->known = true;
    }
  fmt_bud (l, sizeof l, &S.left);
  fmt_bud (r, sizeof r, &S.right);
  fmt_bud (c, sizeof c, &S.kase);
  LOG ("battery: left %s, right %s, case %s", l, r, c);
  battery_recompute ();
}

static int
on_register_reply (sd_bus_message *m, void *ud, sd_bus_error *e)
{
  const sd_bus_error *err = sd_bus_message_get_error (m);

  if (err)
    LOG ("bluez: RegisterBatteryProvider failed: %s", err->message);
  else
    LOG ("bluez: battery provider registered");
  return 0;
}

static void
register_provider (void)
{
  int r = sd_bus_call_method_async (S.sys, NULL, "org.bluez", S.adapter_path, "org.bluez.BatteryProviderManager1", "RegisterBatteryProvider", on_register_reply, NULL, "o", PROVIDER_ROOT);

  if (r < 0)
    LOG ("bluez: cannot call RegisterBatteryProvider: %s", strerror (-r));
}

static void aacp_schedule (uint64_t delay);

static void
aacp_close (const char *why)
{
  if (S.fd < 0)
    return;
  LOG ("aacp: connection closed (%s)", why);
  S.io = sd_event_source_disable_unref (S.io);
  close (S.fd);
  S.fd = -1;
  S.established = false;
  S.have_ear = false;
  S.left.known = S.right.known = S.kase.known = false;
  forget_paused ();
  battery_hide ();
}

static void
aacp_fail (const char *why)
{
  aacp_close (why);
  if (S.dev_connected)
    aacp_schedule (10 * SEC);
}

static void
handle_packet (const uint8_t *d, size_t n)
{
  if (n < 6 || memcmp (d, HDR, sizeof HDR) != 0)
    return;
  switch (d[4])
    {
    case OP_BATTERY:
      if (n >= 7)
        on_battery (d, n);
      break;
    case OP_EAR:
      if (n >= 8)
        on_ear (d[6], d[7]);
      break;
    }
}

static int
on_notify_timer (sd_event_source *s, uint64_t usec, void *ud)
{
  S.timer = sd_event_source_unref (S.timer);
  if (S.fd >= 0 && send (S.fd, PKT_NOTIFY, sizeof PKT_NOTIFY, 0) < 0)
    aacp_fail ("sending notification request failed");
  return 0;
}

static int
on_aacp_io (sd_event_source *s, int fd, uint32_t events, void *ud)
{
  uint8_t buf[1024];
  ssize_t n;

  if (!S.established)
    {
      int err = 0;
      socklen_t len = sizeof err;

      getsockopt (fd, SOL_SOCKET, SO_ERROR, &err, &len);
      if (err)
        {
          LOG ("aacp: connection failed: %s", strerror (err));
          aacp_fail ("connection error");
          return 0;
        }
      S.established = true;
      sd_event_source_set_io_events (S.io, EPOLLIN);
      LOG ("aacp: connected to %s", S.mac);
      if (send (fd, PKT_HANDSHAKE, sizeof PKT_HANDSHAKE, 0) < 0)
        {
          aacp_fail ("handshake failed");
          return 0;
        }
      S.timer = sd_event_source_unref (S.timer);
      sd_event_add_time_relative (S.ev, &S.timer, CLOCK_MONOTONIC, 300000, 0, on_notify_timer, NULL);
      return 0;
    }

  if (events & (EPOLLERR | EPOLLHUP))
    {
      aacp_fail ("connection lost");
      return 0;
    }

  n = recv (fd, buf, sizeof buf, 0);
  if (n < 0 && (errno == EAGAIN || errno == EINTR))
    return 0;
  if (n <= 0)
    {
      aacp_fail (n == 0 ? "closed by the AirPods" : strerror (errno));
      return 0;
    }
  handle_packet (buf, (size_t) n);
  return 0;
}

static void
aacp_start (void)
{
  struct sockaddr_l2 sa = {
    .l2_family = AF_BLUETOOTH,
    .l2_psm = htole16 (AACP_PSM),
    .l2_bdaddr = S.addr,
    .l2_bdaddr_type = BDADDR_BREDR,
  };
  int fd = socket (AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, BTPROTO_L2CAP);

  if (fd < 0)
    {
      LOG ("aacp: socket() failed: %s", strerror (errno));
      aacp_schedule (10 * SEC);
      return;
    }
  if (connect (fd, (struct sockaddr *) &sa, sizeof sa) < 0 && errno != EINPROGRESS)
    {
      LOG ("aacp: connect() failed: %s", strerror (errno));
      close (fd);
      aacp_schedule (10 * SEC);
      return;
    }
  S.fd = fd;
  S.established = false;
  if (sd_event_add_io (S.ev, &S.io, fd, EPOLLOUT, on_aacp_io, NULL) < 0)
    aacp_fail ("sd_event_add_io failed");
}

static int
on_connect_timer (sd_event_source *s, uint64_t usec, void *ud)
{
  S.timer = sd_event_source_unref (S.timer);
  if (S.dev_connected && S.fd < 0)
    aacp_start ();
  return 0;
}

static void
aacp_schedule (uint64_t delay)
{
  S.timer = sd_event_source_disable_unref (S.timer);
  sd_event_add_time_relative (S.ev, &S.timer, CLOCK_MONOTONIC, delay, 0, on_connect_timer, NULL);
}

static void
set_dev_connected (bool c)
{
  if (c == S.dev_connected)
    return;
  S.dev_connected = c;
  LOG ("bluez: %s %s", S.mac, c ? "connected" : "disconnected");
  if (c)
    {
      aacp_schedule (2 * SEC);     /* let BlueZ finish connecting the audio profiles */
    }
  else
    {
      S.timer = sd_event_source_disable_unref (S.timer);
      aacp_close ("device disconnected");
    }
}

static void
query_dev_connected (void)
{
  sd_bus_error err = SD_BUS_ERROR_NULL;
  int v = 0;

  if (sd_bus_get_property_trivial (S.sys, "org.bluez", S.dev_path, "org.bluez.Device1", "Connected", &err, 'b', &v) < 0)
    v = 0;
  sd_bus_error_free (&err);
  set_dev_connected (v);
}

static int
on_dev_props (sd_bus_message *m, void *ud, sd_bus_error *e)
{
  const char *iface, *key;

  if (sd_bus_message_read (m, "s", &iface) < 0 || strcmp (iface, "org.bluez.Device1") != 0)
    return 0;
  if (sd_bus_message_enter_container (m, 'a', "{sv}") < 0)
    return 0;
  while (sd_bus_message_enter_container (m, 'e', "sv") > 0)
    {
      if (sd_bus_message_read (m, "s", &key) < 0)
        return 0;
      if (strcmp (key, "Connected") == 0)
        {
          int v;

          if (sd_bus_message_read (m, "v", "b", &v) >= 0)
            set_dev_connected (v);
        }
      else
        {
          sd_bus_message_skip (m, "v");
        }
      sd_bus_message_exit_container (m);
    }
  return 0;
}

/* After suspend, an rfkill or Bluetooth being switched off and on, BlueZ
 * removes and re-creates the adapter object without restarting. That drops
 * our battery provider registration, so register again when the adapter's
 * BatteryProviderManager1 reappears. */
static int
on_bluez_ifaces_added (sd_bus_message *m, void *ud, sd_bus_error *e)
{
  const char *path, *iface;

  if (sd_bus_message_read (m, "o", &path) < 0 || strcmp (path, S.adapter_path) != 0)
    return 0;
  if (sd_bus_message_enter_container (m, 'a', "{sa{sv}}") < 0)
    return 0;
  while (sd_bus_message_enter_container (m, 'e', "sa{sv}") > 0)
    {
      if (sd_bus_message_read (m, "s", &iface) < 0)
        return 0;
      if (strcmp (iface, "org.bluez.BatteryProviderManager1") == 0)
        {
          LOG ("bluez: adapter %s is back", S.adapter_path);
          register_provider ();
          query_dev_connected ();
          return 0;
        }
      sd_bus_message_skip (m, "a{sv}");
      sd_bus_message_exit_container (m);
    }
  return 0;
}

/* When the adapter goes away, the device object is removed without a
 * Connected=false change: treat it as a disconnection. */
static int
on_bluez_ifaces_removed (sd_bus_message *m, void *ud, sd_bus_error *e)
{
  const char *path;

  if (sd_bus_message_read (m, "o", &path) < 0)
    return 0;
  if (strcmp (path, S.dev_path) == 0 || strcmp (path, S.adapter_path) == 0)
    set_dev_connected (false);
  return 0;
}

static int
on_bluez_owner (sd_bus_message *m, void *ud, sd_bus_error *e)
{
  const char *name, *old_owner, *new_owner;

  if (sd_bus_message_read (m, "sss", &name, &old_owner, &new_owner) < 0)
    return 0;
  if (new_owner && *new_owner)
    {
      LOG ("bluez: service (re)started");
      S.bat_slot = sd_bus_slot_unref (S.bat_slot);
      S.shown_pct = -1;
      register_provider ();
      query_dev_connected ();
      battery_recompute ();
    }
  else
    {
      LOG ("bluez: service stopped");
      set_dev_connected (false);
    }
  return 0;
}

static int
parse_mac (const char *s, bdaddr_t *out)
{
  unsigned v[6];

  if (sscanf (s, "%2x:%2x:%2x:%2x:%2x:%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
    return -1;
  for (int i = 0; i < 6; i++)
    out->b[5 - i] = (uint8_t) v[i];    /* bdaddr_t is little-endian */
  return 0;
}

static int
on_signal (sd_event_source *s, const struct signalfd_siginfo *si, void *ud)
{
  return sd_event_exit (S.ev, 0);
}

int
main (int argc, char **argv)
{
  sigset_t ss;
  int r;

  setvbuf (stderr, NULL, _IOLBF, 0);

  if (argc < 2 || parse_mac (argv[1], &S.addr) < 0)
    {
      fprintf (stderr, "usage: %s <AirPods MAC> [adapter path, default /org/bluez/hci0]\n", argv[0]);
      return 2;
    }
  snprintf (S.mac, sizeof S.mac, "%s", argv[1]);
  for (char *p = S.mac; *p; p++)
    if (*p >= 'a' && *p <= 'f')
      *p -= 32;
  snprintf (S.adapter_path, sizeof S.adapter_path, "%s", argc > 2 ? argv[2] : "/org/bluez/hci0");
  snprintf (S.dev_path, sizeof S.dev_path, "%s/dev_%s", S.adapter_path, S.mac);
  for (char *p = S.dev_path + strlen (S.adapter_path); *p; p++)
    if (*p == ':')
      *p = '_';
  snprintf (S.bat_path, sizeof S.bat_path, "%s/%s", PROVIDER_ROOT, strrchr (S.dev_path, '/') + 1);

  sigemptyset (&ss);
  sigaddset (&ss, SIGTERM);
  sigaddset (&ss, SIGINT);
  sigprocmask (SIG_BLOCK, &ss, NULL);

  if ((r = sd_event_default (&S.ev)) < 0 || (r = sd_event_add_signal (S.ev, NULL, SIGTERM, on_signal, NULL)) < 0 || (r = sd_event_add_signal (S.ev, NULL, SIGINT, on_signal, NULL)) < 0)
    {
      LOG ("sd-event: %s", strerror (-r));
      return 1;
    }
  if ((r = sd_bus_open_system (&S.sys)) < 0 || (r = sd_bus_open_user (&S.user)) < 0)
    {
      LOG ("d-bus: cannot open bus: %s", strerror (-r));
      return 1;
    }
  sd_bus_attach_event (S.sys, S.ev, SD_EVENT_PRIORITY_NORMAL);
  sd_bus_attach_event (S.user, S.ev, SD_EVENT_PRIORITY_NORMAL);
  sd_bus_set_method_call_timeout (S.user, 2 * SEC);

  sd_bus_add_object_manager (S.sys, NULL, PROVIDER_ROOT);
  sd_bus_match_signal (S.sys, NULL, "org.bluez", S.dev_path, "org.freedesktop.DBus.Properties", "PropertiesChanged", on_dev_props, NULL);
  sd_bus_match_signal (S.sys, NULL, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "InterfacesAdded", on_bluez_ifaces_added, NULL);
  sd_bus_match_signal (S.sys, NULL, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved", on_bluez_ifaces_removed, NULL);
  sd_bus_add_match (S.sys, NULL, "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.bluez'", on_bluez_owner, NULL);

  LOG ("aacpd started for %s (%s)", S.mac, S.dev_path);
  register_provider ();
  query_dev_connected ();

  r = sd_event_loop (S.ev);

  aacp_close ("exiting");
  sd_bus_flush_close_unref (S.sys);
  sd_bus_flush_close_unref (S.user);
  sd_event_unref (S.ev);
  return r < 0 ? 1 : 0;
}

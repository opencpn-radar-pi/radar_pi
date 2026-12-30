/******************************************************************************
 *
 * Project:  OpenCPN
 * Purpose:  Radar Plugin
 * Author:   David Register
 *           Dave Cowell
 *           Kees Verruijt
 *           Douwe Fokkema
 *           Sean D'Epagnier
 *           Andrei Bankovs: Raymarine radars
 ***************************************************************************
 *   Copyright (C) 2010 by David S. Register              bdbcat@yahoo.com *
 *   Copyright (C) 2012-2013 by Dave Cowell                                *
 *   Copyright (C) 2012-2025 by Kees Verruijt         canboat@verruijt.net *
 *   Copyright (C) 2014-2025 by Douwe Fokkema             df@percussion.nl *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************
 */

#define RADAR_PI_GLOBALS

#include "radar_pi.h"

#include "Arpa.h"
#include "GuardZone.h"
#include "GuardZoneBogey.h"
#include "Kalman.h"
#include "MessageBox.h"
#include "OptionsDialog.h"
#include "RadarPanel.h"
#include "SelectDialog.h"
#include "icons.h"
#include "navico/NavicoLocate.h"
#include "nmea0183.h"
#include "nmea0183.hpp"
#include "raymarine/RaymarineLocate.h"

#ifdef __WXMSW__
#include <dwmapi.h>

// Asks Windows (10 from 2004 on, and 11) for a dark title bar, and on 11 for
// one in the dialog's own colour. Looked up at run time, so an older Windows
// just keeps its title bar.
static void SetTitleBarDark(wxWindow* window, bool dark) {
  using SetAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
  static SetAttribute set_attribute = []() -> SetAttribute {
    HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll");
    return dwm ? (SetAttribute)::GetProcAddress(dwm, "DwmSetWindowAttribute") : nullptr;
  }();
  if (!set_attribute) {
    return;
  }
  const DWORD kUseImmersiveDarkMode = 20, kCaptionColor = 35, kTextColor = 36, kColorDefault = 0xFFFFFFFF;
  HWND hwnd = (HWND)window->GetHWND();
  BOOL on = dark;
  set_attribute(hwnd, kUseImmersiveDarkMode, &on, sizeof(on));
  const wxColour back = window->GetBackgroundColour();
  COLORREF caption = dark ? RGB(back.Red(), back.Green(), back.Blue()) : kColorDefault;
  set_attribute(hwnd, kCaptionColor, &caption, sizeof(caption));
  // Black, as on the buttons: the white of a dark title bar is too bright at night
  COLORREF text = dark ? RGB(0, 0, 0) : kColorDefault;
  set_attribute(hwnd, kTextColor, &text, sizeof(text));
}
#endif

void DimeRadarWindow(wxWindow* window) {
  DimeWindow(window);
#ifdef __WXMSW__
  if (window && window->IsTopLevel()) {
    const wxColour back = window->GetBackgroundColour();
    SetTitleBarDark(window, back.IsOk() && back.GetLuminance() < 0.5);
  }
#endif
}

namespace RadarPlugin {
using ::NMEA0183;
int g_verbose;
#undef M_SETTINGS
#define M_SETTINGS m_settings

// the class factories, used to create and destroy instances of the PlugIn

extern "C" DECL_EXP opencpn_plugin* create_pi(void* ppimgr) { return new radar_pi(ppimgr); }

extern "C" DECL_EXP void destroy_pi(opencpn_plugin* p) { delete p; }

/********************************************************************************************************/
//   Distance measurement for simple sphere
/********************************************************************************************************/

double local_distance(GeoPosition pos1, GeoPosition pos2) {
  double s1 = deg2rad(pos1.lat);
  double l1 = deg2rad(pos1.lon);
  double s2 = deg2rad(pos2.lat);
  double l2 = deg2rad(pos2.lon);
  double theta = l2 - l1;

  // Spherical Law of Cosines
  double dist = acos(sin(s1) * sin(s2) + cos(s1) * cos(s2) * cos(theta));

  dist = fabs(rad2deg(dist)) * 60;  // nautical miles/degree
  return dist;
}

double local_bearing(GeoPosition pos1, GeoPosition pos2) {
  double s1 = deg2rad(pos1.lat);
  double l1 = deg2rad(pos1.lon);
  double s2 = deg2rad(pos2.lat);
  double l2 = deg2rad(pos2.lon);
  double theta = l2 - l1;

  double y = sin(theta) * cos(s2);
  double x = cos(s1) * sin(s2) - sin(s1) * cos(s2) * cos(theta);

  double brg = MOD_DEGREES_FLOAT(rad2deg(atan2(y, x)));
  return brg;
}

static double radar_distance(GeoPosition pos1, GeoPosition pos2, char unit) {
  double dist = local_distance(pos1, pos2);

  switch (unit) {
    case 'M':  // statute miles
      dist = dist * 1.1515;
      break;
    case 'K':  // kilometers
      dist = dist * 1.852;
      break;
    case 'm':  // meters
      dist = dist * 1852.0;
      break;
    case 'N':  // nautical miles
      break;
  }
  return dist;
}

/*
 * Given a geo position and distance and bearing, what is the geo position
 * of that indicated point?
 *
 * Distance in m, bearing in radians
 */
GeoPosition local_position(GeoPosition& pos, double distance, double bearing) {
  const double R = 6378100.;  // Radius of the Earth
  double lat = deg2rad(pos.lat);
  double lon = deg2rad(pos.lon);

  lat = asin(sin(lat) * cos(distance / R) + cos(lat) * sin(distance / R) * cos(bearing));
  lon += atan2(sin(bearing) * sin(distance / R) * cos(lat), cos(distance / R) - sin(lat) * sin(lat));

  GeoPosition r;

  r.lat = rad2deg(lat);
  r.lon = rad2deg(lon);
  return r;
}

//---------------------------------------------------------------------------------------------------------
//
//    Radar PlugIn Implementation
//
//---------------------------------------------------------------------------------------------------------

enum { TIMER_ID = 51 };
enum { UPDATE_TIMER_ID = 52 };

#define UPDATE_INTERVAL 500
BEGIN_EVENT_TABLE(radar_pi, wxEvtHandler)
EVT_TIMER(TIMER_ID, radar_pi::OnTimerNotify)
EVT_TIMER(UPDATE_TIMER_ID, radar_pi::TimedUpdate)
END_EVENT_TABLE()

//---------------------------------------------------------------------------------------------------------
//
//          PlugIn initialization and de-init
//
//---------------------------------------------------------------------------------------------------------

radar_pi::radar_pi(void* ppimgr) : opencpn_plugin_118(ppimgr), m_raymarine_locator(0) {
  m_boot_time = wxGetUTCTimeMillis();
  m_initialized = false;
  m_late_init_done = false;
  m_predicted_position_initialised = false;

  M_SETTINGS = {0};

  // Create the PlugIn icons
  initialize_images();
  m_pdeficon = new wxBitmap(*_img_radar_blank);

  m_opengl_mode = OPENGL_UNKOWN;
  m_opengl_mode_changed = false;
  m_opencpn_gl_context = 0;
  m_opencpn_gl_context_broken = false;

  m_timer = 0;
  m_update_timer = 0;
  for (int r = 0; r < RADARS; r++) {
    m_context_menu_control_id[r] = -1;
  }

  m_first_init = true;
  m_color_scheme = PI_GLOBAL_COLOR_SCHEME_DAY;
}

radar_pi::~radar_pi() {}

/*
 * Init() is called -every- time that the plugin is enabled. If a user is being nasty
 * they can enable/disable multiple times in the overview. Grrr!
 *
 */

int radar_pi::Init(void) {
  if (m_initialized) {
    // Whoops, shouldn't happen
    return PLUGIN_OPTIONS;
  }

  if (m_first_init) {
#ifdef __WXMSW__
    WSADATA wsaData;
    // Initialize Winsock
    DWORD r = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (r != 0) {
      wxLogError(wxT("Unable to initialise Windows Sockets, error %d"), r);
      // Might as well give up now
      return 0;
    }
    LOG_TRANSMIT(wxT("Windows sockets initialized"));
#endif

    AddLocaleCatalog(_T("opencpn-radar_pi"));

    m_pconfig = GetOCPNConfigObject();
    m_first_init = false;
  }

  time_t now = time(0);

  // Font can change so initialize every time
  m_font = GetOCPNGUIScaledFont_PlugIn(_T("Dialog"));
  m_fat_font = m_font;
  m_fat_font.SetWeight(wxFONTWEIGHT_BOLD);
  m_fat_font.SetPointSize(m_font.GetPointSize() + 1);
  m_small_font.SetPointSize(m_font.GetPointSize() - 1);
  m_max_canvas = 0;
  m_context_menu_canvas_index = -1;

  m_var = 0.0;
  m_var_source = VARIATION_SOURCE_NONE;
  m_bpos_set = false;
  m_ownship.lat = nan("");
  m_ownship.lon = nan("");
  m_cursor_pos.lat = nan("");
  m_cursor_pos.lon = nan("");
  m_right_click_pos.lat = nan("");
  m_right_click_pos.lon = nan("");

  m_guard_bogey_seen = false;
  m_guard_bogey_confirmed = false;
  m_sent_toolbar_button = TB_NONE;
  m_toolbar_button = TB_NONE;
  m_opengl_mode_changed = false;
  m_notify_radar_window_viz = false;
  m_notify_control_dialog = false;

  m_render_busy = false;
  m_bogey_dialog = 0;
  m_alarm_sound_timeout = 0;
  m_guard_bogey_timeout = 0;
  m_bpos_timestamp = now;
  m_hdt = 0.0;
  m_hdt_timeout = now + WATCHDOG_TIMEOUT;
  m_hdm_timeout = now + WATCHDOG_TIMEOUT;
  m_var_timeout = now + WATCHDOG_TIMEOUT;
  m_cog_timeout = now;
  m_cog = 0.;
  m_COGAvg = 0.;
  m_heading_source = HEADING_NONE;
  m_vp_rotation = 0.;
  m_arpa_max_range = BASE_ARPA_DIST;

  // Set default settings before we load config. Prevents random behavior on uninitalized behavior.
  // For instance, LOG_XXX messages before config is loaded.
  m_settings.verbose = 0;
  m_settings.overlay_transparency = DEFAULT_OVERLAY_TRANSPARENCY;
  g_verbose = 0;
  m_settings.refreshrate = 1;
  m_settings.threshold_blue = 255;
  m_settings.threshold_red = 255;
  m_settings.threshold_green = 255;
  m_settings.enable_cog_heading = false;
  m_settings.AISatARPAoffset = 50;
  m_ais_drawgl_broken = false;
  m_arpa = 0;
  for (size_t r = 0; r < RADARS; r++) {
    m_sorted_tx_radars[r] = 0;
  }

  // Get a pointer to the opencpn display canvas, to use as a parent for the UI
  // dialog
  m_parent_window = GetOCPNCanvasWindow();
  m_shareLocn = GetPluginDataDir("radar_pi") + wxFileName::GetPathSeparator() + _T("data") + wxFileName::GetPathSeparator();

  m_pMessageBox = new MessageBox;
  m_pMessageBox->Create(m_parent_window, this);
  LOG_INFO(wxT(PLUGIN_VERSION_WITH_DATE));

  m_navico_locator = 0;
  m_raymarine_locator = 0;

  // Create objects before config, so config can set data in it
  // This does not start any threads or generate any UI.
  for (size_t r = 0; r < RADARS; r++) {
    m_radar[r] = new RadarInfo(this, r);
    m_settings.show_radar[r] = true;
    m_settings.dock_radar[r] = false;
    m_settings.window_pos[r] = wxPoint(30 + 540 * r, 120);

    // #206: Discussion on whether at this point the contour length
    // is really 6. The assert() proves this in debug (alpha) releases.
    assert(m_radar[r]->m_min_contour_length == 6);
  }
  // make the guard zones
  for (size_t z = 0; z < GUARD_ZONES; z++) {
    m_guard_zone[z] = new GuardZone(this);
  }

  m_GPS_filter = new GPSKalmanFilter();

  //    And load the configuration items
  if (LoadConfig()) {
    LOG_INFO(wxT("Configuration file values initialised"));
    LOG_INFO(wxT("Log verbosity = %d. To modify, set VerboseLog to sum of:"), g_verbose);
    LOG_INFO(wxT("VERBOSE  = %d"), LOGLEVEL_VERBOSE);
    LOG_INFO(wxT("DIALOG   = %d"), LOGLEVEL_DIALOG);
    LOG_INFO(wxT("TRANSMIT = %d"), LOGLEVEL_TRANSMIT);
    LOG_INFO(wxT("RECEIVE  = %d"), LOGLEVEL_RECEIVE);
    LOG_INFO(wxT("GUARD    = %d"), LOGLEVEL_GUARD);
    LOG_INFO(wxT("ARPA     = %d"), LOGLEVEL_ARPA);
    LOG_INFO(wxT("REPORTS  = %d"), LOGLEVEL_REPORTS);
    LOG_VERBOSE(wxT("VERBOSE  log is enabled"));
    LOG_DIALOG(wxT("DIALOG   log is enabled"));
    LOG_TRANSMIT(wxT("TRANSMIT log is enabled"));
    LOG_RECEIVE(wxT("RECEIVE  log is enabled"));
    LOG_GUARD(wxT("GUARD    log is enabled"));
    LOG_ARPA(wxT("ARPA     log is enabled"));
    LOG_REPORTS(wxT("REPORTS  log is enabled"));
  } else {
    wxLogError(wxT("configuration file values initialisation failed"));
    return 0;  // give up
  }
  //    This PlugIn needs a toolbar icon

  wxString svg_normal = m_shareLocn + wxT("radar_standby.svg");
  wxString svg_rollover = m_shareLocn + wxT("radar_searching.svg");
  wxString svg_toggled = m_shareLocn + wxT("radar_active.svg");
  m_tool_id = InsertPlugInToolSVG(wxT("Radar"), svg_normal, svg_rollover, svg_toggled, wxITEM_NORMAL, wxT("Radar"),
                                  _("Radar plugin with support for multiple radars"), NULL, RADAR_TOOL_POSITION, 0, this);

  // CacheSetToolbarToolBitmaps(BM_ID_RED, BM_ID_BLANK);
  // Now that the settings are made we can initialize the RadarInfos
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    m_radar[r]->Init();
    StartRadarLocators(r);
  }
  // and get rid of any radars we're not using
  for (size_t r = M_SETTINGS.radar_count; r < RADARS; r++) {
    if (m_radar[r]) delete m_radar[r];
    m_radar[r] = 0;
  }

 
  for (size_t r = 0; r < MAX_CHART_CANVAS; r++) {
    m_draw_time_overlay_ms[r] = 0;
  }

  if (!m_arpa) {
    m_arpa = new Arpa(this);
  }

  m_initialized = true;
  SetRadarWindowViz();
  TimedControlUpdate();

  //    In order to avoid an ASSERT on msw debug builds,
  //    we need to create a dummy menu to act as a surrogate parent of the created MenuItems
  //    The Items will be re-parented when added to the real context meenu

  wxMenu dummy_menu;

  wxMenuItem* mi1 = new wxMenuItem(&dummy_menu, -1, _("Show radar"));
  wxMenuItem* mi2 = new wxMenuItem(&dummy_menu, -1, _("Hide radar"));

  wxMenuItem* mi4 = new wxMenuItem(&dummy_menu, -1, _("Acquire radar target"));
  wxMenuItem* mi5 = new wxMenuItem(&dummy_menu, -1, _("Delete radar target"));
  wxMenuItem* mi6 = new wxMenuItem(&dummy_menu, -1, _("Delete all radar targets"));

#ifdef __WXMSW__
  wxFont* qFont = OCPNGetFont(_("Menu"), 10);
  mi1->SetFont(*qFont);
  mi2->SetFont(*qFont);
  mi4->SetFont(*qFont);
  mi5->SetFont(*qFont);
  mi6->SetFont(*qFont);
#endif

  m_context_menu_show_id = AddCanvasContextMenuItem(mi1, this);
  m_context_menu_hide_id = AddCanvasContextMenuItem(mi2, this);
  m_context_menu_acquire_radar_target = AddCanvasContextMenuItem(mi4, this);
  m_context_menu_delete_radar_target = AddCanvasContextMenuItem(mi5, this);
  m_context_menu_delete_all_radar_targets = AddCanvasContextMenuItem(mi6, this);
  m_context_menu_show = true;
  m_context_menu_arpa = false;
  SetCanvasContextMenuItemViz(m_context_menu_show_id, false);

  LOG_VERBOSE(wxT("Initialized plugin transmit=%d/%d "), m_settings.show_radar[0], m_settings.show_radar[1]);

  m_notify_time_ms = 0;
  m_timer = new wxTimer(this, TIMER_ID);
  m_update_timer = new wxTimer(this, UPDATE_TIMER_ID);
  m_update_timer->Start(UPDATE_INTERVAL);
  
  return PLUGIN_OPTIONS;
}

void radar_pi::LateInit(void) {
  m_late_init_done = true;
  LOG_VERBOSE(wxT("LateInit done, AIS drawing enabled"));
}

void radar_pi::StartRadarLocators(size_t r) {
  if ((m_radar[r]->m_radar_type == RT_3G || m_radar[r]->m_radar_type == RT_4GA || m_radar[r]->m_radar_type == RT_HaloA ||
       m_radar[r]->m_radar_type == RT_HaloB) &&
      m_navico_locator == NULL) {
    m_navico_locator = new NavicoLocate(this);
    if (m_navico_locator->Run() != wxTHREAD_NO_ERROR) {
      wxLogError(wxT("unable to start Navico Radar Locator thread"));
    }
  }
  if ((m_radar[r]->m_radar_type == RM_E120 || m_radar[r]->m_radar_type == RM_QUANTUM) && m_raymarine_locator == NULL) {
    m_raymarine_locator = new RaymarineLocate(this);
    if (m_raymarine_locator->Run() != wxTHREAD_NO_ERROR) {
      wxLogError(wxT("unable to start Raymarine Radar Locator thread"));
    } else {
      LOG_INFO(wxT("radar_pi Raymarine locator started"));
    }
  }
}

void radar_pi::StopRadarLocators() {
  if (m_navico_locator) {
    m_navico_locator->Shutdown();
    m_navico_locator->Wait();
    delete m_navico_locator;
    m_navico_locator = 0;
  }

  if (m_raymarine_locator) {
    m_raymarine_locator->Shutdown();
    m_raymarine_locator->Wait();
    delete m_raymarine_locator;
    m_raymarine_locator = 0;
  }
}

/**
 * DeInit() is called when OpenCPN is quitting or when the user disables the plugin.
 *
 * This should get rid of all on-screen objects and deallocate memory.
 */

bool radar_pi::DeInit(void) {
  if (!m_initialized) {
    return false;
  }
  if (m_arpa) {
    delete m_arpa;
    m_arpa = 0;
  }
  LOG_INFO(wxT("DeInit of plugin"));

  m_initialized = false;

  if (m_timer) {
    m_timer->Stop();
    delete m_timer;
    m_timer = 0;
  }
  if (m_update_timer) {
    m_update_timer->Stop();
    delete m_update_timer;
    m_update_timer = 0;
  }

  // Before the receive threads stop: a radar this OpenCPN switched on should
  // not keep transmitting after it quits (#256).
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    m_radar[r]->StandbyIfWeStartedTransmit();
  }

  StopRadarLocators();

  // Stop processing in all radars.
  // This waits for the receive threads to stop and removes the dialog, so that its settings
  // can be saved.
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    m_radar[r]->Shutdown();
  }

  if (m_bogey_dialog) {
    delete m_bogey_dialog;  // This will also save its current pos in m_settings
    m_bogey_dialog = 0;
  }
  SaveConfig();

  for (size_t z = 0; z < GUARD_ZONES; z++) {
    if (m_guard_zone[z]) {
      delete m_guard_zone[z];
      m_guard_zone[z] = 0;
    }
  }

  RemoveCanvasContextMenuItem(m_context_menu_show_id);
  RemoveCanvasContextMenuItem(m_context_menu_hide_id);
  RemoveCanvasContextMenuItem(m_context_menu_acquire_radar_target);
  RemoveCanvasContextMenuItem(m_context_menu_delete_radar_target);
  RemoveCanvasContextMenuItem(m_context_menu_delete_all_radar_targets);
  LOG_INFO(wxT("radar_pi Context menus removed"));

  // Delete the RadarInfo objects. This will call their destructor and delete all data.
  // To guard against recursive entry for redraw set the global radar_count to zero.
  size_t radar_count = M_SETTINGS.radar_count;
  for (size_t r = 0; r < radar_count; r++) {
    delete m_radar[r];
    m_radar[r] = 0;
  }
  M_SETTINGS.radar_count = 0;

  if (m_pMessageBox) {
    delete m_pMessageBox;
    m_pMessageBox = 0;
  }

  if (m_GPS_filter) {
    delete m_GPS_filter;
    m_GPS_filter = 0;
  }

  // No need to delete wxWindow stuff, wxWidgets does this for us.
  LOG_VERBOSE(wxT("DeInit of plugin done"));
  return true;
}

int radar_pi::GetAPIVersionMajor() { return MY_API_VERSION_MAJOR; }
int radar_pi::GetAPIVersionMinor() { return MY_API_VERSION_MINOR; }
int radar_pi::GetPlugInVersionMajor() { return PLUGIN_VERSION_MAJOR; }
int radar_pi::GetPlugInVersionMinor() { return PLUGIN_VERSION_MINOR; }
int radar_pi::GetPlugInVersionPatch() { return PLUGIN_VERSION_PATCH; }
int radar_pi::GetPlugInVersionPost() { return PLUGIN_VERSION_TWEAK; }
const char* radar_pi::GetPlugInVersionPre() { return PKG_PRERELEASE; }
const char* radar_pi::GetPlugInVersionBuild() { return PKG_BUILD_INFO; }

wxBitmap* radar_pi::GetPlugInBitmap() { return m_pdeficon; }

wxString radar_pi::GetCommonName() { return wxT("Radar"); }

wxString radar_pi::GetShortDescription() { return _("Radar PlugIn"); }

wxString radar_pi::GetLongDescription() {
  return _("Radar PlugIn with support for Garmin, Raymarine and Navico radars") + wxT("\n") + wxT(PLUGIN_VERSION_WITH_DATE);
}

void radar_pi::SetDefaults(void) {
  // This will be called upon enabling a PlugIn via the user Dialog.
  // We don't need to do anything special here.
}

bool radar_pi::EnsureRadarSelectionComplete(bool force) {
  bool any = false;
  size_t r;

  if (!force) {
    for (r = 0; r < M_SETTINGS.radar_count; r++) {
      if (m_radar[r]->m_radar_type != RT_MAX) {
        any = true;
      }
    }
  }
  if (any && !force) {
    return true;
  }

  LOG_DIALOG(wxT("EnsureRadarSelectionComplete not yet so show selection dialog"));
  return MakeRadarSelection();
}

bool radar_pi::MakeRadarSelection() {
  bool ret = false;

  size_t radar_count;
  size_t r;

  m_initialized = false;
  SelectDialog dlg(m_parent_window, this);
  if (dlg.ShowModal() == wxID_OK) {
    StopRadarLocators();
    // delete all radars
    radar_count = m_settings.radar_count;
    for (size_t r = 0; r < radar_count; r++) {
      if (m_radar[r]) {
        m_radar[r]->Shutdown();
        LOG_INFO(wxT("Shutdown radar %i done"), r);
        RemoveCanvasContextMenuItem(m_context_menu_control_id[r]);
        delete m_radar[r];
        m_radar[r] = 0;

        LOG_INFO(wxT("Shutdown radar %i ready"), r);
      }
    }
    LOG_INFO(wxT("All radars deleted by MakeRadarSelection"));
    m_settings.radar_count = 0;
    r = 0;
    for (size_t i = 0; i < RT_MAX; i++) {
      if (dlg.m_selected[i]->GetValue()) {
        if (!m_radar[r]) {
          m_settings.window_pos[r] = wxPoint(100 + 512 * r, 100);
          m_settings.control_pos[r] = wxDefaultPosition;
          m_radar[r] = new RadarInfo(this, r);
        }
        m_radar[r]->m_radar_type = (RadarType)i;  // modify type of existing radar ?
        StartRadarLocators(r);
        r++;
        M_SETTINGS.radar_count = r;
        ret = true;
      }
    }

    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      if (!m_radar[r]) {
        continue;
      }
      m_radar[r]->Init();
    }
    for (size_t r = M_SETTINGS.radar_count; r < RADARS; r++) {
      if (m_radar[r]) {
        m_radar[r]->Shutdown();
        delete m_radar[r];
        m_radar[r] = 0;
      }
    }
    SetRadarWindowViz();
    TimedControlUpdate();
  }
  m_initialized = true;
  SaveConfig();
  return ret;
}

void radar_pi::ShowPreferencesDialog(wxWindow* parent) {
  LOG_DIALOG(wxT("ShowPreferencesDialog"));

  bool oldShow = M_SETTINGS.show;
  M_SETTINGS.show = false;
  M_SETTINGS.reset_radars = false;
  NotifyRadarWindowViz();

  if (EnsureRadarSelectionComplete(false)) {
    OptionsDialog dlg(parent, this, m_settings, m_radar[0]->m_radar_type);

    if (dlg.ShowModal() == wxID_OK) {
      m_settings = dlg.GetSettings();
      if (EnsureRadarSelectionComplete(m_settings.reset_radars)) {
        M_SETTINGS.reset_radars = false;
      }
      if (!m_guard_bogey_confirmed && m_alarm_sound_timeout && m_settings.guard_zone_timeout) {
        m_alarm_sound_timeout = time(0) + m_settings.guard_zone_timeout;
      }
    }
  }

  M_SETTINGS.show = oldShow;
  NotifyRadarWindowViz();
}

// A different thread (or even the control dialog itself) has changed state and now
// the radar window and control visibility needs to be reset. It can't call SetRadarWindowViz()
// directly so we redirect via flag and main thread.
void radar_pi::NotifyRadarWindowViz() { m_notify_radar_window_viz = true; }

// A different thread (or even the control dialog itself) has changed state and now
// the content of the control dialog needs to be reset (but not its visibility, that is what
// NotifyRadarWindowViz() does.)
//
void radar_pi::NotifyControlDialog() { m_notify_control_dialog = true; }

void radar_pi::SetRadarWindowViz(bool reparent) {
  for (size_t r = 0; r < m_settings.radar_count; r++) {
    bool showThisRadar = m_settings.show && m_settings.show_radar[r];
    bool showThisControl = m_settings.show && m_settings.show_radar_control[r];
    LOG_DIALOG(wxT("RadarWindow[%d] show=%d showcontrol=%d"), r, showThisRadar, showThisControl);
    m_radar[r]->ShowRadarWindow(showThisRadar);

    m_radar[r]->ShowControlDialog(showThisControl, reparent);
    m_radar[r]->UpdateTransmitState();
  }
}

/**
 * OpenCPN is about to show a context menu.
 *
 * Adjust our context menu items so that they are correct for the given canvas.
 *
 * @param canvasIndex      Canvas #
 */
void radar_pi::PrepareContextMenu(int canvasIndex) {
  int arpa_targets = GetArpaTargetCount();
  bool targets_tracked = arpa_targets > 0;
  bool show = m_settings.show;
  bool enableShowRadarControl = false;
  bool arpa = arpa_targets == 0;
  bool overlay = m_settings.show                                                                 // radar shown
                 && NumberOfTxOverlayRadars(canvasIndex)                                           // overlay desired
                 && !isnan(m_cursor_pos.lat) && !isnan(m_cursor_pos.lon);                        // position available

  bool show_acq_delete = overlay && targets_tracked;

  LOG_DIALOG(wxT("PrepareContextMenu for canvas %d"), canvasIndex);
  LOG_DIALOG(wxT("arpa=%d show=%d enableShowRadarControl=%d"), arpa, show, enableShowRadarControl);

  // SetCanvasContextMenuItemGrey(m_context_menu_delete_radar_target, arpa);
  // SetCanvasContextMenuItemGrey(m_context_menu_delete_all_radar_targets, arpa);
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
  LOG_DIALOG(wxT(" overlay=%i, r=%u, settings.show=%i"), overlay, r, m_settings.show_radar_control[r]);
    if (m_settings.show_radar_control[r] == 0) {
      // SetCanvasContextMenuItemGrey(m_context_menu_control_id[r], enableShowRadarControl);
      SetCanvasContextMenuItemViz(m_context_menu_control_id[r], show);
    } else {
      SetCanvasContextMenuItemViz(m_context_menu_control_id[r], false);
    }
  }
  SetCanvasContextMenuItemViz(m_context_menu_show_id, !show);
  SetCanvasContextMenuItemViz(m_context_menu_hide_id, show);

  SetCanvasContextMenuItemViz(m_context_menu_acquire_radar_target, overlay);
  SetCanvasContextMenuItemViz(m_context_menu_delete_radar_target, show_acq_delete);
  SetCanvasContextMenuItemViz(m_context_menu_delete_all_radar_targets, targets_tracked);
}

int radar_pi::GetArpaTargetCount(void) {
  int arpa_targets = 0;

  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    if (m_arpa) arpa_targets += m_arpa->GetTargetCount();
  }
  return arpa_targets;
}

//********************************************************************************
// Operation Dialogs - Control, Manual, and Options

void radar_pi::ShowRadarControl(int radar, bool show, bool reparent) {
  LOG_DIALOG(wxT("ShowRadarControl(%d, %d)"), radar, (int)show);
  m_settings.show_radar_control[radar] = show;
  m_radar[radar]->ShowControlDialog(show, reparent);
}

void radar_pi::OnControlDialogClose(RadarInfo* ri) {
  if (ri->m_control_dialog) {
    m_settings.control_pos[ri->m_radar] = ri->m_control_dialog->GetPosition();
  }
  m_settings.show_radar_control[ri->m_radar] = false;
  if (ri->m_control_dialog) {
    ri->m_control_dialog->HideDialog();
  }
}

void radar_pi::ConfirmGuardZoneBogeys() {
  m_guard_bogey_confirmed = true;  // This will stop the sound being repeated
}

//*******************************************************************************
// ToolBar Actions

int radar_pi::GetToolbarToolCount(void) { return 1; }

/*
 * The radar icon is clicked. In previous versions all sorts of behavior was linked to clicking on the button, which wasn't very
 * 'discoverable' -- hard to find out what your options are.
 * In this version there are two behaviors.
 * - If the radar windows are not shown:
 *    - If the radar overlay is active and the radar control dialog is not shown, we show that control dialog only.
 *    - Else show the radar windows.
 * - Else close all radar windows and control dialogs.
 *
 * that way all state decisions are visual, without extra timers.
 *
 */
void radar_pi::OnToolbarToolCallback(int id) {
  if (!m_initialized) {
    return;
  }
  if (!EnsureRadarSelectionComplete(false)) {
    return;
  }

  LOG_DIALOG(wxT("OnToolbarToolCallback"));

  if (m_pMessageBox->UpdateMessage(false)) {
    // Conditions for radar not satisfied, hide radar windows
    m_settings.show = 0;
    LOG_DIALOG(wxT("OnToolbarToolCallback set show 0"));
    SetRadarWindowViz();
    return;
  }

  if (m_settings.show) {
    LOG_DIALOG(wxT("OnToolbarToolCallback show"));
    // Show the control dialogs of all overlay radars
    for (int i = 0; i < CANVAS_COUNT; i++) {
      RadarInfo *ri_r;
      for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
        {
          wxCriticalSectionLocker lock(m_sort_tx_radars);
          ri_r = m_sorted_tx_radars[r];
        }
        if (ri_r) {
          if (!ri_r->m_control_dialog || !ri_r->m_control_dialog->IsShown()) {
            LOG_DIALOG(wxT("OnToolbarToolCallback: Show control canvas %d"), i);
            ShowRadarControl(ri_r->m_radar, true);
          }
        }
      }
    }
  }

  if (m_settings.show) {  // to do
    LOG_DIALOG(wxT("OnToolbarToolCallback: Hide radar windows"));
    m_settings.show = 0;
    SetRadarWindowViz();
  } else {
    LOG_DIALOG(wxT("OnToolbarToolCallback: Show radar windows"));
    m_settings.show = 1;

    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      LOG_DIALOG(wxT("OnToolbarToolCallback: show controls for radar %i"), r);
      if (m_settings.show_radar_control[r] == 0) {
        ShowRadarControl(r, true);
      }
    }

    SetRadarWindowViz();
  }
  UpdateState();
}

void radar_pi::OnContextMenuItemCallback(int id) {
  if (!EnsureRadarSelectionComplete(false)) {
    return;
  }
  // find out which canvas the click is on
  m_context_menu_canvas_index = GetCanvasIndexUnderMouse();
  if (m_context_menu_canvas_index > -1 && m_context_menu_canvas_index < CANVAS_COUNT) {
  }

  if (id == m_context_menu_hide_id) {
    m_settings.show = false;
    SetRadarWindowViz();
  } else if (id == m_context_menu_show_id) {
    m_settings.show = true;
    SetRadarWindowViz();
  } else if (id == m_context_menu_acquire_radar_target) {
    if (m_right_click_pos.lat < 90. && m_right_click_pos.lat > -90. && m_right_click_pos.lon < 180. &&
        m_right_click_pos.lon > -180.) {
      RadarInfo *best_radar = FindBestRadarForTarget(m_right_click_pos);
      if (best_radar && m_arpa &&                  // radar exists
          m_settings.show &&                                   // radar shown
          HaveOverlay() &&                                     // overlay desired
          best_radar->m_state.GetValue() == RADAR_TRANSMIT) {  // Radar  transmitting
        ExtendedPosition target_pos;
        target_pos.pos = m_right_click_pos;
        target_pos.dlat_dt = 0.;
        target_pos.dlon_dt = 0.;
        target_pos.sd_speed_kn = 0.;
        target_pos.speed_kn = 0.;
        target_pos.time = 0;
        m_arpa->AcquireNewMARPATarget(best_radar, target_pos);
      } else {
        LOG_INFO(wxT(" **error right click pos lat=%f, lon=%f"), m_right_click_pos.lat, m_right_click_pos.lon);
      }
    }
  } else if (id == m_context_menu_delete_radar_target) {
    // Targets can also be deleted when the overlay is not shown
    // In this case targets can be made by a guard zone in a radarwindow
    if (m_settings.show) {
      if (m_arpa) {
        m_arpa->DeleteTarget(m_right_click_pos);
      }
    }
  } else if (id == m_context_menu_delete_all_radar_targets) {
    if (m_arpa) {
      m_arpa->DeleteAllTargets();
    }
  } else {
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      if (id == m_context_menu_control_id[r]) {
        LOG_DIALOG(wxT("OnToolbarToolCallback: show controls for radar %i"), r);
        if (m_settings.show_radar_control[r] == 0) {
          ShowRadarControl(r, true);
        }
      }
    }
  }
}

void radar_pi::PassHeadingToOpenCPN() {
  wxString nmea;
  char sentence[40];
  char checksum = 0;
  char* p;

  snprintf(sentence, sizeof(sentence), "RAHDT,%.1f,T", m_hdt);

  for (p = sentence; *p; p++) {
    checksum ^= *p;
  }

  nmea.Printf(wxT("$%s*%02X\r\n"), sentence, (unsigned)checksum);
  LOG_TRANSMIT(wxT("Passing heading '%s'"), nmea.c_str());
  PushNMEABuffer(nmea);
}

/**
 * Check any guard zones
 *
 */
void radar_pi::CheckGuardZoneBogeys(void) {
  bool bogeys_found = false;
  time_t now = time(0);
  wxString text;

  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    if (M_SETTINGS.radar_count > 1) {
      text << m_radar[r]->m_name;
      text << wxT(":\n");
    }
    if (m_radar[r]->m_state.GetValue() == RADAR_TRANSMIT) {
      bool bogeys_found_this_radar = false;

      for (size_t z = 0; z < GUARD_ZONES; z++) {
        int bogeys = m_guard_zone[z]->GetBogeyCount(r);
        if (bogeys > m_settings.guard_zone_threshold) {
          bogeys_found = true;
          bogeys_found_this_radar = true;
        }
        text << _(" Zone") << wxT(" ") << z + 1 << wxT(": ");
        if (bogeys > m_settings.guard_zone_threshold) {
          text << bogeys;
        } else if (bogeys >= 0) {
          text << wxT("(");
          text << bogeys;
          text << wxT(")");
        } else {
          text << wxT("-");
        }
        text << wxT("\n");
      }
      LOG_GUARD(wxT("Radar %c: CheckGuardZoneBogeys found=%d confirmed=%d"), r + 'A', bogeys_found_this_radar,
                m_guard_bogey_confirmed);
    }
  }

  if (bogeys_found) {
    if (!m_guard_bogey_confirmed && TIMED_OUT(now, m_alarm_sound_timeout) && m_settings.guard_zone_timeout) {
      // If the last time is 10 seconds ago we ping a sound, unless the user
      // confirmed
      m_alarm_sound_timeout = now + m_settings.guard_zone_timeout;

      if (!m_settings.alert_audio_file.IsEmpty()) {
        PlugInPlaySound(m_settings.alert_audio_file);
      } else {
        wxBell();
      }
    }
    m_guard_bogey_seen = true;
    m_guard_bogey_timeout = 0;
  } else if (m_guard_bogey_seen) {  // First time here after bogey disappeared. Start timer.
    m_guard_bogey_timeout = now + CONFIRM_RESET_TIMEOUT;
    m_guard_bogey_seen = false;
    m_alarm_sound_timeout = 0;
  } else if (TIMED_OUT(now, m_guard_bogey_timeout)) {  // No bogeys and timer elapsed, now reset confirmed
    m_guard_bogey_confirmed = false;                   // Reset for next time we see bogeys
    m_alarm_sound_timeout = 0;
  }

  if (!m_guard_bogey_confirmed && m_alarm_sound_timeout > 0) {
    if (text.length() > 0) {
      text << wxT("\n");
    }
    text << _("Next alarm in");
    text << wxString::Format(wxT(" %d s"), m_alarm_sound_timeout - now);
  }

  if (bogeys_found && !m_bogey_dialog) {
    m_bogey_dialog = new GuardZoneBogey;
    m_bogey_dialog->Create(m_parent_window, this);
  }
  if (m_bogey_dialog) {
    m_bogey_dialog->ShowBogeys(text, bogeys_found, m_guard_bogey_confirmed);
  }
}

void radar_pi::SetRadarHeading(double heading, bool isTrue) {
  wxCriticalSectionLocker lock(m_exclusive);
  time_t now = time(0);
  if (!wxIsNaN(heading)) {
    if (m_heading_source == HEADING_FIXED) {
      m_hdt = heading;
      return;
    }
    if (isTrue) {
      m_heading_source = HEADING_RADAR_HDT;
      m_hdt = heading;
      m_hdt_timeout = now + m_settings.heading_timeout;
    } else {
      m_heading_source = HEADING_RADAR_HDM;
      m_hdm = heading;
      m_hdt = heading + m_var;
      m_hdm_timeout = now + m_settings.heading_timeout;
    }
  } else if (m_heading_source == HEADING_RADAR_HDM || m_heading_source == HEADING_RADAR_HDT) {
    // no heading on radar and heading source is still radar
    m_heading_source = HEADING_NONE;
  }
}

void radar_pi::UpdateHeadingPositionState() {
  {
    wxCriticalSectionLocker lock(m_exclusive);
    time_t now = time(0);

    if (m_bpos_set && TIMED_OUT(now, m_bpos_timestamp + WATCHDOG_TIMEOUT && !m_settings.pos_is_fixed)) {
      // If the position data is 10s old reset our position.
      // Note that the watchdog is reset every time we receive a position.
      m_bpos_set = false;
      m_predicted_position_initialised = false;
      LOG_VERBOSE(wxT("Lost Boat Position data"));
    }
    if (m_settings.pos_is_fixed) m_bpos_set = true;

    switch (m_heading_source) {
      case HEADING_NONE:
        break;
      case HEADING_FIXED:
        break;
      case HEADING_FIX_COG:
      case HEADING_FIX_HDT:
      case HEADING_NMEA_HDT:
      case HEADING_RADAR_HDT:
        if (TIMED_OUT(now, m_hdt_timeout)) {
          // If the position data is 10s old reset our heading.
          // Note that the watchdog is reset every time we receive a heading.
          m_heading_source = HEADING_NONE;
          LOG_VERBOSE(wxT("Lost Heading data"));
        }
        break;
      case HEADING_FIX_HDM:
      case HEADING_NMEA_HDM:
      case HEADING_RADAR_HDM:
        if (TIMED_OUT(now, m_hdm_timeout)) {
          // If the position data is 10s old reset our heading.
          // Note that the watchdog is continuously reset every time we receive a
          // heading
          m_heading_source = HEADING_NONE;
          LOG_VERBOSE(wxT("Lost Heading data"));
        }
        break;
    }

    if (m_var_source != VARIATION_SOURCE_NONE && TIMED_OUT(now, m_var_timeout)) {
      m_var_source = VARIATION_SOURCE_NONE;
      LOG_VERBOSE(wxT("Lost Variation source"));
    }
  }
}

/**
 * This is called whenever OpenCPN is drawing the chart, about halfway through its
 * process, e.g. as the last part of RenderGLOverlay(), and by the timer.
 *
 * This happens on the main (GUI) thread.
 */
void radar_pi::ScheduleWindowRefresh() {
  int drawTime = 0;
  int millis = 0;
  int renderPPI[RADARS];
  int render_overlay[MAX_CHART_CANVAS];
  int doppler_count = 0;

  CLEAR_STRUCT(renderPPI);
  CLEAR_STRUCT(render_overlay);

  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    m_radar[r]->RefreshDisplay();
    drawTime += (renderPPI[r] = m_radar[r]->GetDrawTime());
    doppler_count += m_radar[r]->GetDopplerCount();
  }

  int max_canvas = GetCanvasCount();
  for (int r = 0; r < max_canvas; r++) {
    drawTime += (render_overlay[r] = m_draw_time_overlay_ms[r]);
  }

  int refreshrate = m_settings.refreshrate.GetValue();
  if (refreshrate > 1 && drawTime < 500) {
    // 1 = 1 per s, 1000ms between draws, no additional refreshes
    // 2 = 2 per s,  500ms
    // 3 = 4 per s,  250ms
    // 4 = 8 per s,  125ms
    // 5 = 16 per s,  64ms
    millis = (1000 - drawTime) / (1 << (refreshrate - 1)) + drawTime;

    LOG_VERBOSE(wxT("rendering took %i ms, PPI0=%i ms, PPI1=%i, Overlay0=%i, Overlay1=%i, doppler=%d next render in %i ms"),
                drawTime, renderPPI[0], renderPPI[1], render_overlay[0], render_overlay[1], doppler_count, millis);

    m_timer->StartOnce(millis);

  } else {
    LOG_VERBOSE(wxT("rendering took %i ms, PPI0=%i ms, PPI1=%i, Overlay0=%i, Overlay1=%i, doppler=%d no next extra render"),
                drawTime, renderPPI[0], renderPPI[1], render_overlay[0], render_overlay[1], doppler_count);
  }
}

void radar_pi::OnTimerNotify(wxTimerEvent& event) {
  if (!EnsureRadarSelectionComplete(false)) {
    return;
  }

  if (m_settings.show) {  // Is radar enabled?
    bool ppi_visible = false;

    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      if (m_settings.show_radar[r]) {
        ppi_visible = true;
      }
    }
    // always refresh canvas0 if radar window is visible
    // and refresh canvas with overlay
    for (int r = 0; r < CANVAS_COUNT; r++) {
      wxWindow* canvas = GetCanvasByIndex(r);
      if (NumberOfTxOverlayRadars(r) || (r == 0 && ppi_visible)) {
        if (canvas) {
          canvas->Refresh(false);
        } else {
          LOG_INFO(wxT("**error canvas NOT OK, r=%i"), r);
        }
      }
    }
  }
}

// Called between 1 and 10 times per second by RenderGLOverlay call
void radar_pi::TimedControlUpdate() {
  if (!m_initialized) {
    return;
  }
  if (m_heading_source == HEADING_FIXED) {
    while (m_settings.fixed_heading_value >= 360.) m_settings.fixed_heading_value -= 360;
    while (m_settings.fixed_heading_value < -180.) m_settings.fixed_heading_value += 360;
    SetRadarHeading(m_settings.fixed_heading_value);
  }
  wxLongLong now = wxGetUTCTimeMillis();
  if (!m_notify_control_dialog && !TIMED_OUT(now, m_notify_time_ms + 500)) {
    return;  // Don't run this more often than 2 times per second
  }
  // following is to prevent crash in RadarPanel::ShowFrame on m_aui_mgr->Update() line 222,
  if (m_max_canvas <= 0 || (m_max_canvas > 1 && m_current_canvas_index == 0)) {
    return;
  }

  m_notify_time_ms = now;

  bool updateAllControls = m_notify_control_dialog;
  m_notify_control_dialog = false;
  if (m_opengl_mode_changed || m_notify_radar_window_viz) {
    m_opengl_mode_changed = false;
    m_notify_radar_window_viz = false;
    SetRadarWindowViz(true);
    updateAllControls = true;
  }

  if (m_pMessageBox->IsShown() || (g_verbose != 0)) {
    wxString t;
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      if (m_radar[r]->m_state.GetValue() != RADAR_OFF) {
        wxCriticalSectionLocker lock(m_radar[r]->m_exclusive);

        t << wxString::Format(wxT("%s\npackets %d/%d\nspokes %d/%d/%d\n"), m_radar[r]->m_name.c_str(),
                              m_radar[r]->m_statistics.packets, m_radar[r]->m_statistics.broken_packets,
                              m_radar[r]->m_statistics.spokes, m_radar[r]->m_statistics.broken_spokes,
                              m_radar[r]->m_statistics.missing_spokes);
        if (m_radar[r]->m_radar_type == RM_E120) {
          t << wxString::Format(wxT("Magnetron current %d\n"), m_radar[r]->m_magnetron_current.GetValue());
          double mag_hours = (double)m_radar[r]->m_magnetron_time.GetValue() / 10.;
          t << wxString::Format(wxT("Magnetron hours %5.1f\n"), mag_hours);
          t << wxString::Format(wxT("Signal strength %d\n"), m_radar[r]->m_signal_strength.GetValue());
        }

        int rot = m_radar[r]->m_rotation_period.GetValue();
        double rpm = 60000.0 / rot;

        LOG_RECEIVE(wxT("Radar RPM=%f rot=%d ms\n"), rpm, rot);

        if (rpm >= 10.0 && rpm <= 180.0) {  // Print when speed seems okay
          t << wxString::Format(wxT("RPM %3.1f (%d ms)\n"), rpm, rot);
        }
      }
    }
    m_pMessageBox->SetStatisticsInfo(t);

    IF_LOG_AT_LEVEL(LOGLEVEL_RECEIVE) {
      if (t.length() > 0) {
        t.Replace(wxT("\n"), wxT(" "));
        LOG_RECEIVE(wxT("%s"), t.c_str());
      }
    }
  }

  // Always reset the counters, so they don't show huge numbers after IsShown changes
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    wxCriticalSectionLocker lock(m_radar[r]->m_exclusive);

    m_radar[r]->m_statistics.broken_packets = 0;
    m_radar[r]->m_statistics.broken_spokes = 0;
    m_radar[r]->m_statistics.missing_spokes = 0;
    m_radar[r]->m_statistics.packets = 0;
    m_radar[r]->m_statistics.spokes = 0;
  }

  wxString info;
  switch (m_heading_source) {
    case HEADING_NONE:
      break;
    case HEADING_FIX_HDM:
    case HEADING_NMEA_HDM:
    case HEADING_RADAR_HDM:
      info = wxT(" ");
      break;
    case HEADING_FIX_COG:
      info = _("COG");
      break;
    case HEADING_FIXED:
      info = _("Fixed");
      break;
    case HEADING_FIX_HDT:
    case HEADING_NMEA_HDT:
      info = _("HDT");
      break;
    case HEADING_RADAR_HDT:
      info = _("RADAR");
      break;
  }
  if (info.Len() > 0 && !wxIsNaN(m_hdt)) {
    info << wxString::Format(wxT(" %3.1f"), m_hdt);
  }
  m_pMessageBox->SetTrueHeadingInfo(info);
  info = _("");
  switch (m_heading_source) {
    case HEADING_FIXED:
      break;
    case HEADING_NONE:
    case HEADING_FIX_COG:
    case HEADING_FIX_HDT:
    case HEADING_NMEA_HDT:
    case HEADING_RADAR_HDT:
      info = wxT(" ");
      break;
    case HEADING_FIX_HDM:
    case HEADING_NMEA_HDM:
      info = _("HDM");
      if (info.Len() > 0 && !wxIsNaN(m_hdm)) {
        info << wxString::Format(wxT(" %3.1f"), m_hdm);
      }
      break;
    case HEADING_RADAR_HDM:
      info = _("RADAR");
      break;
  }

  m_pMessageBox->SetMagHeadingInfo(info);
  m_pMessageBox->UpdateMessage(false);

  UpdateAllControlStates(updateAllControls);
  UpdateState();
}

void radar_pi::SortTxRadars() {
  // Collect transmitting radars
  wxCriticalSectionLocker lock(m_sort_tx_radars);
  std::vector<RadarInfo *> tx;
  size_t radar_count = M_SETTINGS.radar_count;
  tx.reserve(radar_count);
  for (size_t r = 0; r < radar_count; r++) {
    if (m_radar[r] && m_radar[r]->m_state.GetValue() == RADAR_TRANSMIT) {
      tx.push_back(m_radar[r]);
    }
  }

  if (tx.size() > 1) {
    // Sort: small range first -> larger m_pixels_per_meter first
    std::sort(tx.begin(), tx.end(), [](RadarInfo *a, RadarInfo *b) {
      // Null checks shouldn't be necessary here but keep defensive
      if (!a) return false;
      if (!b) return true;
      return a->m_pixels_per_meter > b->m_pixels_per_meter;
    });
  }

  // If no transmitting radars, clear m_sorted_tx_radars and return.
  if (tx.empty()) {
    for (size_t i = 0; i < RADARS; ++i) m_sorted_tx_radars[i] = nullptr;
    return;
  }

  // Get starting r for searches and overlays
  size_t i = 0;
  double last_overlay_pix_per_m[MAX_CHART_CANVAS];

  for (; i < tx.size() && i < radar_count; ++i) {
    m_sorted_tx_radars[i] = tx[i];
    if (i == 0) {
      if (m_sorted_tx_radars[0]) {
        m_sorted_tx_radars[0]->m_start_r = 0;
        for (int j = 0; j < CANVAS_COUNT; j++) {
          last_overlay_pix_per_m[j] = 0.;
          m_sorted_tx_radars[0]->m_start_overlay_r[j] = 0;
        }
      }
    } else {
      // Set starting r for searches
      if (m_sorted_tx_radars[i - 1] && m_sorted_tx_radars[i - 1]->m_pixels_per_meter != 0.) {
        m_sorted_tx_radars[i]->m_start_r =
            (int)(m_sorted_tx_radars[i]->m_spoke_len_max * m_sorted_tx_radars[i]->m_pixels_per_meter /
                  m_sorted_tx_radars[i - 1]->m_pixels_per_meter);
      } else {
        m_sorted_tx_radars[i]->m_start_r = 0;
      }
      for (int j = 0; j < CANVAS_COUNT; j++) {
        if (last_overlay_pix_per_m[j] != 0.) {
          m_sorted_tx_radars[i]->m_start_overlay_r[j] =
              (int)(tx[i]->m_spoke_len_max * m_sorted_tx_radars[i]->m_pixels_per_meter / last_overlay_pix_per_m[j]);
        } else {
          m_sorted_tx_radars[i]->m_start_overlay_r[j] = 0;
        }
      }
    }
    for (int j = 0; j < CANVAS_COUNT; j++) {
      // If this is an overlay radar, save the pix/m for next i
      if (m_sorted_tx_radars[i] && m_sorted_tx_radars[i]->m_overlay_canvas[j].GetValue()) {
        last_overlay_pix_per_m[j] = m_sorted_tx_radars[i]->m_pixels_per_meter;
      }
    }
  }
  // Fill fixed-size array, pad with nullptr
  for (; i < RADARS; ++i) {
    m_sorted_tx_radars[i] = nullptr;
  }
}


void radar_pi::TimedUpdate(wxTimerEvent &event) {
  // Started in Init(), running every 500 ms
  // No screen output in this thread

  // Check if initialized
  if (!m_initialized) {
    return;
  }
  size_t radar_count = M_SETTINGS.radar_count;
  // update own ship position to best estimate
  ExtendedPosition intermediate_pos;
  if (m_predicted_position_initialised) {
    m_GPS_filter->Predict(&m_last_fixed, &m_expected_position);
  }
  m_ownship = m_expected_position.pos;
  // Update radar position offset from GPS
  if (m_heading_source != HEADING_NONE && !wxIsNaN(m_hdt)) {
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      wxCriticalSectionLocker lock(m_radar[r]->m_exclusive);
      if (m_radar[r]) {
        m_radar[r]->SetRadarPosition(m_ownship, m_hdt);
      }
    }
  }
  {
    wxCriticalSectionLocker lock(m_exclusive);
    SortTxRadars();
  }
   // Delete all ARPA targets when there is no radar transmitting
  if (m_arpa && m_arpa->GetTargetCount() > 0) {
    wxCriticalSectionLocker lock(m_sort_tx_radars);
    if (!m_sorted_tx_radars[0]) {   // no radar transmitting
      m_arpa->DeleteAllTargets();
    }
  }

  
  // Refresh ARPA targets
  // Refresh radar with smallest range first
  bool arpa_on = false;
  
  // Is there at least one guardzone with ARPA on?
  if (m_arpa) {
    for (int i = 0; i < GUARD_ZONES; i++) {
      if (m_guard_zone[i]->m_arpa_on) {
        arpa_on = true;
      }
    }
  }
  // Or any targets already present?
  if (m_arpa->GetTargetCount() > 0) {
    arpa_on = true;
  }
  // Then refresh targets
  if (arpa_on) {
    m_arpa->RefreshAllArpaTargets();
  }

  // All existing targets refreshed now.
  // Now search for new targets, all guardzones
  for (int i = 0; i < GUARD_ZONES; i++) {
    if (m_guard_zone[i]->m_arpa_on) {
      m_guard_zone[i]->SearchTargets();
    }
  }

  // int doppler = false;  // todo activate Doppler in target tracking?
  // int autotrack = false;


  UpdateHeadingPositionState();
  // Check the age of "radar_seen", if too old radar_seen = false
  bool any_data_seen = false;
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    if (m_radar[r]) {
      wxCriticalSectionLocker lock(m_radar[r]->m_exclusive);
      int state = m_radar[r]->m_state.GetValue();  // Safe, protected by lock
      if (state == RADAR_TRANSMIT) {
        any_data_seen = true;
      }
      if (!m_settings.show            // No radar shown
          || state != RADAR_TRANSMIT  // Radar not transmitting
          || !m_bpos_set) {           // No overlay possible (yet)
                                      // Conditions for ARPA not fulfilled, delete all targets
      }
      m_radar[r]->UpdateTransmitState();
    }
  }
  bool transmitting_radar_present;
  {
    wxCriticalSectionLocker lock(m_sort_tx_radars);
    transmitting_radar_present = m_sorted_tx_radars[0];
  }
 
  if (!transmitting_radar_present || !m_bpos_set) {
    m_arpa->RadarLost();  // conditions for target tracking not set, delete all targets
  }
  if (any_data_seen && m_settings.show) {
    CheckGuardZoneBogeys();
  }
  if (m_settings.pass_heading_to_opencpn && m_heading_source >= HEADING_RADAR_HDM) {
    PassHeadingToOpenCPN();
  }
}


void radar_pi::UpdateAllControlStates(bool all) {
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    m_radar[r]->UpdateControlState(all);
  }
}

void radar_pi::UpdateState(void) {
  if (m_settings.show == false) {
    m_toolbar_button = TB_HIDDEN;
  } else {
    RadarState state = RADAR_OFF;
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      state = wxMax(state, (RadarState)m_radar[r]->m_state.GetValue());
    }
    m_toolbar_button = g_toolbarIconColor[state];
  }
  CacheSetToolbarToolBitmaps();

  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    m_radar[r]->CheckTimedTransmit();
  }
}

void radar_pi::SetOpenGLMode(OpenGLMode mode) {
  if (m_opengl_mode != mode) {
    m_opengl_mode = mode;
    // Can't hide/show the windows from here, this becomes recursive because the Chart display
    // is managed by wxAuiManager as well.
    m_opengl_mode_changed = true;
  }
}

wxGLContext* radar_pi::GetChartOpenGLContext() { return m_opencpn_gl_context; }

//**************************************************************************************************
// Radar Image Graphic Display Processes
//**************************************************************************************************

bool radar_pi::RenderOverlay(wxDC& dc, PlugIn_ViewPort* vp) {
  if (!m_initialized || !m_late_init_done) {
    return true;
  }

  LOG_DIALOG(wxT("RenderOverlay"));

  SetOpenGLMode(OPENGL_OFF);
  return true;
}

// Called by Plugin Manager on main system process cycle

bool radar_pi::RenderGLOverlayMultiCanvas(wxGLContext* pcontext, PlugIn_ViewPort* vp, int canvasIndex, int priority) {
  GeoPosition radar_pos;

  if (priority != 0) return false;
  if (!m_late_init_done || !m_initialized) {  // Wait with GL stuff until OpenCPN is done with init of it.
    return true;
  }
  // prevent this being called recursively
  // no critical section locker (will wait), better to return immediately
  if (m_render_busy) {
    LOG_INFO(wxT("error render busy"));
    return true;
  }
  m_render_busy = true;
  // update own ship position to best estimate
  ExtendedPosition intermediate_pos;
  if (m_predicted_position_initialised) {
    m_GPS_filter->Predict(&m_last_fixed, &m_expected_position);
  }
  m_ownship = m_expected_position.pos;
  // Update radar position offset from GPS
  if (m_heading_source != HEADING_NONE && !wxIsNaN(m_hdt)) {
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      m_radar[r]->SetRadarPosition(m_ownship, m_hdt);
    }
  }

  wxLongLong now = wxGetUTCTimeMillis();
  m_current_canvas_index = canvasIndex;
  m_max_canvas = GetCanvasCount();

  if (m_max_canvas <= 0 || m_current_canvas_index >= m_max_canvas) {
    m_render_busy = false;
    return true;
  }
  if (!m_initialized) {
    m_render_busy = false;
    return true;
  }

  m_vp = vp;

  LOG_DIALOG(wxT("RenderGLOverlayMultiCanvas context=%p canvas=%d"), pcontext, canvasIndex);
  m_opencpn_gl_context = pcontext;
  if (!m_opencpn_gl_context && !m_opencpn_gl_context_broken) {
    LOG_INFO(wxT("OpenCPN does not pass OpenGL context. Resize of OpenCPN window may be broken!"));
  }
  m_opencpn_gl_context_broken = m_opencpn_gl_context == 0;

  SetOpenGLMode(OPENGL_ON);

  if (vp->rotation != m_vp_rotation) {
    wxCriticalSectionLocker lock(m_exclusive);

    m_cog_timeout = time(0) + m_COGAvgSec;
    m_cog = m_COGAvg;
    m_vp_rotation = vp->rotation;
  }
  if (!m_initialized) {
    m_render_busy = false;
    return true;
  }
  RadarInfo* ri;
  {
    wxCriticalSectionLocker lock(m_sort_tx_radars);
    ri = m_sorted_tx_radars[0];
  }
  if (M_SETTINGS.show                                     // Radar shown
      && NumberOfTxOverlayRadars(m_current_canvas_index)  // Overlay desired
      && m_heading_source != HEADING_NONE                 // Heading is valid
      && ri && ri->GetRadarPosition(&radar_pos)) {        // Boat position known

    GeoPosition pos_min = {vp->lat_min, vp->lon_min};
    GeoPosition pos_max = {vp->lat_max, vp->lon_max};
    double max_distance = radar_distance(pos_min, pos_max, 'm');
    // max_distance is the length of the diagonal of the viewport. If the boat
    // were centered, the max length to the edge of the screen is exactly half that.
    double edge_distance = max_distance / 2.0;
    int auto_range_meters = (int)edge_distance;
    if (auto_range_meters < 50) {
      auto_range_meters = 50;
    }

    wxPoint boat_center;
    GetCanvasPixLL(vp, &boat_center, radar_pos.lat, radar_pos.lon);

    // if this radar is overlayed on multiple canvases only adjust auto range on one of them.
    // Autorange is active for any radar on the highest canvas where it is the only radar
    
    int overlay_radar_count = 0;
    ri = NULL;
  
    if (!m_initialized) {
      m_render_busy = false;
      return true;
    }
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      ri = m_sorted_tx_radars[r];
      overlay_radar_count = 0;
      if (!ri) {
        continue;
      }
      int canvas = CANVAS_COUNT - 1;
      for (; canvas >= 0; canvas--) {
        if (ri->m_overlay_canvas[canvas].GetValue()) {  // is this radar overlayd on this canvas?
          wxCriticalSectionLocker lock(m_sort_tx_radars);
          overlay_radar_count = NumberOfTxOverlayRadars(canvas);
          if (overlay_radar_count == 1) {
            break;  // highest canvas with 1 overlay -> autorange for this radar
          }
        }
      }
      if (ri && overlay_radar_count == 1 && canvasIndex == canvas) {
        ri->SetAutoRangeMeters(auto_range_meters);
      }
    }

    //    Calculate image scale factor
    double dist_y, v_scale_ppm;
    GetCanvasLLPix(vp, wxPoint(0, vp->pix_height - 1), &pos_max.lat, &pos_max.lon);  // is pix_height a mapable coordinate?
    GetCanvasLLPix(vp, wxPoint(0, 0), &pos_min.lat, &pos_min.lon);
    dist_y = radar_distance(pos_min, pos_max, 'm');  // Distance of height of display - meters
    v_scale_ppm = 1.0;
    if (dist_y > 0.) {
      // v_scale_ppm = vertical pixels per meter
      v_scale_ppm = vp->pix_height / dist_y;  // pixel height of screen div by equivalent meters
    }
    double rotation = MOD_DEGREES_FLOAT(rad2deg(vp->rotation + vp->skew * m_settings.skew_factor));

    LOG_DIALOG(wxT("dialog RenderRadarOverlay lat=%g lon=%g v_scale_ppm=%g vp_rotation=%g skew=%g scale=%f rot=%g"), vp->clat, vp->clon,
               vp->view_scale_ppm, vp->rotation, vp->skew, v_scale_ppm, rotation);


    glPushAttrib(GL_COLOR_BUFFER_BIT | GL_LINE_BIT | GL_HINT_BIT);  // Save state
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
     // Render the guard zone
    double guard_rotate = rotation + GetHeadingTrue() + OPENGL_ROTATION;
    glPushMatrix();
    glTranslated(boat_center.x, boat_center.y, 0);
    glRotated(guard_rotate, 0.0, 0.0, 1.0);
    glScaled(v_scale_ppm, v_scale_ppm, 1.);
    RenderGuardZone();
    glPopMatrix();

    if (!m_initialized) {
      m_render_busy = false;
      return true;
    }
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      // if radar is transmitting and has overlay on current canvas
      // No wxCriticalSectionLocker here will hang_up
      RadarInfo *ri_r;
      {
        wxCriticalSectionLocker lock(m_sort_tx_radars);
        ri_r = m_sorted_tx_radars[r];
      }
      if (ri_r && ri_r->m_overlay_canvas[m_current_canvas_index].GetValue()) {
        ri_r->RenderRadarImage1(boat_center, v_scale_ppm, rotation, true);
      }
    }
  }
 
  m_draw_time_overlay_ms[canvasIndex] = (wxGetUTCTimeMillis() - now).GetLo();
  if (canvasIndex == 0) {
    ScheduleWindowRefresh();
  }
  TimedControlUpdate();
  m_render_busy = false;
  return true;
}

void radar_pi::RenderGuardZone() {
  int start_bearing = 0, end_bearing = 0;
  GLubyte red = 0, green = 200, blue = 0,
    alpha = m_settings.guard_zone_transparency;  // alpha sets transparancy of guard zones on overlay

  for (size_t z = 0; z < GUARD_ZONES; z++) {
    if (m_guard_zone[z]->m_alarm_on || m_guard_zone[z]->m_arpa_on || m_guard_zone[z]->m_show_time + 5 > time(0)) {
      if (m_guard_zone[z]->m_type == GZ_CIRCLE) {
        start_bearing = 0;
        end_bearing = 359;
      } else {
        start_bearing = m_guard_zone[z]->m_start_bearing;
        end_bearing = m_guard_zone[z]->m_end_bearing;
      }
      switch (m_settings.guard_zone_render_style) {
        case 1:
          glColor4ub((GLubyte)255, (GLubyte)0, (GLubyte)0, (GLubyte)255);
          DrawOutlineArc(m_guard_zone[z]->m_outer_range, m_guard_zone[z]->m_inner_range, start_bearing, end_bearing,
                         true);
          break;
        case 2:
          glColor4ub(red, green, blue, alpha);
          DrawOutlineArc(m_guard_zone[z]->m_outer_range, m_guard_zone[z]->m_inner_range, start_bearing, end_bearing,
                         false);
        // fall thru
        default:
          glColor4ub(red, green, blue, alpha);
          DrawFilledArc(m_guard_zone[z]->m_outer_range, m_guard_zone[z]->m_inner_range, start_bearing, end_bearing);
      }
    }
    red = 0;
    green = 0;
    blue = 200;
  }
}


// Will return number of transmitting overlay radars on canvas
int radar_pi::NumberOfTxOverlayRadars(int canvas_index) {
  // Validate canvas index
  if (canvas_index < 0 || canvas_index >= CANVAS_COUNT) {
    return 0;
  }
  int count = 0;
  // Check tx radars only
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    RadarInfo *ri_r;
    {
      wxCriticalSectionLocker lock(m_sort_tx_radars);
      ri_r = m_sorted_tx_radars[r];
    }
    if (!ri_r) {
      break;
    }
    if (ri_r->m_overlay_canvas[canvas_index].GetValue()) {
      count++;
    }
  }
  return count;
}

bool radar_pi::LoadConfig(void) {
  wxFileConfig* pConf = m_pconfig;
  int v, x, y, state;
  wxString s;
  if (pConf) {
    pConf->SetPath(wxT("/Settings"));
    pConf->Read(wxT("ConfigVersionString"), &s, "");
    if (sscanf(s.c_str(), "Version %d.%d.%d", &v, &x, &y) == 3) {
      wxLogInfo(wxT("Detected OpenCPN Version %d.%d.%d"), v, x, y);
      if (v == 5 && x == 8 && y <= 4) {
        wxLogError(wxT("Version %d.%d.%d cannot draw AIS targets on PPI; disabling this feature\n"), v, x, y);
        m_ais_drawgl_broken = true;
      }
    }

    pConf->Read(wxT("COGUPAvgSeconds"), &m_COGAvgSec, 15);
    m_COGAvgSec = wxMin(m_COGAvgSec, MAX_COG_AVERAGE_SECONDS);  // Bound the array size
    for (int i = 0; i < m_COGAvgSec; i++) {
      m_COGTable[i] = NAN;
    }

    pConf->SetPath(wxT("/Plugins/Radar"));

    // Valgrind: This needs to be set before we set range, since that uses this
    pConf->Read(wxT("RangeUnits"), &v, RANGE_NAUTIC);
    m_settings.range_units = (RangeUnits)wxMax(wxMin(v, 2), 0);

    pConf->Read(wxT("VerboseLog"), &g_verbose, 0);

    pConf->Read(wxT("DockSize"), &v, 0);
    m_settings.dock_size = v;

    pConf->Read(wxT("HeadingTimeout"), &m_settings.heading_timeout, HEADING_TIMEOUT);
    pConf->Read(wxT("FixedHeading"), &m_settings.fixed_heading, 0);
    if (m_settings.fixed_heading == 1) {
      m_heading_source = HEADING_FIXED;
    }
    pConf->Read(wxT("FixedHeadingValue"), &m_settings.fixed_heading_value, 0);
    if (m_settings.fixed_heading == 1) {
      while (m_settings.fixed_heading_value >= 360.) m_settings.fixed_heading_value -= 360.;
      while (m_settings.fixed_heading_value < -180.) m_settings.fixed_heading_value += 360.;
      SetRadarHeading(m_settings.fixed_heading_value);
    }
    pConf->Read(wxT("FixedPosition"), &m_settings.pos_is_fixed, 0);
    pConf->Read(wxT("FixedLatValue"), &m_settings.fixed_pos.lat, 0);
    pConf->Read(wxT("FixedLonValue"), &m_settings.fixed_pos.lon, 0);
    pConf->Read(wxT("RadarDescription"), &m_settings.radar_description_text, _("empty"));
    for (int i = 0; i < GUARD_ZONES; i++) {
      pConf->Read(wxString::Format(wxT("Zone%dStartBearing"), i), &m_guard_zone[i]->m_start_bearing, 0);
      pConf->Read(wxString::Format(wxT("Zone%dEndBearing"), i), &m_guard_zone[i]->m_end_bearing, 0);
      pConf->Read(wxString::Format(wxT("Zone%dOuterRange"), i), &m_guard_zone[i]->m_outer_range, 0);
      pConf->Read(wxString::Format(wxT("Zone%dInnerRange"), i), &m_guard_zone[i]->m_inner_range, 0);
      pConf->Read(wxString::Format(wxT("Zone%dType"), i), &v, 0);
      pConf->Read(wxString::Format(wxT("Zone%dAlarmOn"), i), &m_guard_zone[i]->m_alarm_on, 0);
      pConf->Read(wxString::Format(wxT("Zone%dArpaOn"), i), &m_guard_zone[i]->m_arpa_on, 0);
      m_guard_zone[i]->SetType((GuardZoneType)v);
    }

    size_t n = 0;
    for (int r = 0; r < RADARS; r++) {
      RadarInfo* ri = m_radar[n];
      if (ri == NULL) {
        wxLogError(wxT("Cannot load radar %d as the object is not initialised"), r + 1);
        continue;
      }
      pConf->Read(wxString::Format(wxT("Radar%dType"), r), &s, "unknown");
      ri->m_radar_type = RT_MAX;  // = not used
      for (int i = 0; i < RT_MAX; i++) {
        if (s.IsSameAs(RadarTypeName[i])) {
          ri->m_radar_type = (RadarType)i;
          break;
        }
      }
      if (ri->m_radar_type == RT_MAX) {
        continue;  // This happens if someone changed the name in the config file or
                   // we drop support for a type or rename it.
      }

      pConf->Read(wxString::Format(wxT("Radar%dInterface"), r), &s, "0.0.0.0");
      radar_inet_aton(s.c_str(), &ri->m_radar_interface_address.addr);
      ri->m_radar_interface_address.port = 0;
      pConf->Read(wxString::Format(wxT("Radar%dAddress"), r), &s, "0.0.0.0");
      radar_inet_aton(s.c_str(), &ri->m_radar_address.addr);
      ri->m_radar_address.port = htons(RadarOrder[ri->m_radar_type]);
      pConf->Read(wxString::Format(wxT("Radar%dLocationInfo"), r), &s, " ");
      ri->SetRadarLocationInfo(RadarLocationInfo(s));

      pConf->Read(wxString::Format(wxT("Radar%dRange"), r), &v, 2000);
      ri->m_range.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dRotation"), r), &v, 0);
      if (v == ORIENTATION_HEAD_UP) {
        v = ORIENTATION_STABILIZED_UP;
      }
      ri->m_orientation.Update(v);

      pConf->Read(wxString::Format(wxT("Radar%dTransmit"), r), &v, 0);
      ri->m_boot_state.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dMinContourLength"), r), &ri->m_min_contour_length, 4);
      if (ri->m_min_contour_length > 10) ri->m_min_contour_length = 5;  // Prevent user and system error
      pConf->Read(wxString::Format(wxT("Radar%dDopplerAutoTrack"), r), &v, 0);
      ri->m_autotrack_doppler.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dThreshold"), r), &v, 0);
      ri->m_threshold.Update(v);

      pConf->Read(wxString::Format(wxT("Radar%dTrailsState"), r), &state, RCS_OFF);
      pConf->Read(wxString::Format(wxT("Radar%dTrails"), r), &v, 0);
      ri->m_target_trails.Update(v, (RadarControlState)state);
      LOG_VERBOSE(wxT("Radar %d Target trails value %d state %d read from ini file"), r, v, state);
      pConf->Read(wxString::Format(wxT("Radar%dTrueTrailsMotion"), r), &v, 1);
      ri->m_trails_motion.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dMainBangSize"), r), &v, 0);
      ri->m_main_bang_size.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dAntennaForward"), r), &v, 0);
      ri->m_antenna_forward.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dAntennaStarboard"), r), &v, 0);
      ri->m_antenna_starboard.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dRangeAdjustment"), r), &v, 0);
      ri->m_range_adjustment.Update(v);
      pConf->Read(wxString::Format(wxT("Radar%dRunTimeOnIdle"), r), &v, 1);
      ri->m_timed_run.Update(v);

      for (int i = 0; i < MAX_CHART_CANVAS; i++) {
        pConf->Read(wxString::Format(wxT("Radar%dOverlayCanvas%d"), r, i), &v, 0);
        ri->m_overlay_canvas[i].Update(v);
      }

      pConf->Read(wxString::Format(wxT("Radar%dUid"), r), &v, 0);
      pConf->Read(wxString::Format(wxT("Radar%dWindowShow"), r), &m_settings.show_radar[n], true);
      pConf->Read(wxString::Format(wxT("Radar%dWindowDock"), r), &m_settings.dock_radar[n], false);
      pConf->Read(wxString::Format(wxT("Radar%dWindowPosX"), r), &x, 30 + 540 * n);
      pConf->Read(wxString::Format(wxT("Radar%dWindowPosY"), r), &y, 120);
      m_settings.window_pos[n] = wxPoint(x, y);
      pConf->Read(wxString::Format(wxT("Radar%dControlShow"), r), &m_settings.show_radar_control[n], false);
      pConf->Read(wxString::Format(wxT("Radar%dTargetShow"), r), &v, true);
      ri->m_target_on_ppi.Update(v);

      pConf->Read(wxString::Format(wxT("Radar%dControlPosX"), r), &x, wxDefaultPosition.x);
      pConf->Read(wxString::Format(wxT("Radar%dControlPosY"), r), &y, wxDefaultPosition.y);
      m_settings.control_pos[n] = wxPoint(x, y);
      LOG_DIALOG(wxT("LoadConfig: show_radar[%d]=%d control=%d,%d"), n, v, x, y);
      pConf->Read(wxT("AlarmPosX"), &x, 25);
      pConf->Read(wxT("AlarmPosY"), &y, 175);
      m_settings.alarm_pos = wxPoint(x, y);
      pConf->Read(wxT("EnableCOGHeading"), &m_settings.enable_cog_heading, false);
      pConf->Read(wxT("AISatARPAoffset"), &m_settings.AISatARPAoffset, 50);
      if (m_settings.AISatARPAoffset < 10 || m_settings.AISatARPAoffset > 300) m_settings.AISatARPAoffset = 50;

      n++;
    }
    m_settings.radar_count = n;

    pConf->Read(wxT("AlertAudioFile"), &m_settings.alert_audio_file, m_shareLocn + wxT("alarm.wav"));
    pConf->Read(wxT("ColourStrong"), &s, "red");
    m_settings.strong_colour = wxColour(s);
    pConf->Read(wxT("ColourIntermediate"), &s, "green");
    m_settings.intermediate_colour = wxColour(s);
    pConf->Read(wxT("ColourWeak"), &s, "blue");
    m_settings.weak_colour = wxColour(s);
    pConf->Read(wxT("ColourArpaEdge"), &s, "white");
    m_settings.arpa_colour = wxColour(s);
    pConf->Read(wxT("ColourAISText"), &s, "rgb(100,100,100)");
    m_settings.ais_text_colour = wxColour(s);
    pConf->Read(wxT("ColourPPIBackground"), &s, "rgb(0,0,50)");
    m_settings.ppi_background_colour = wxColour(s);
    pConf->Read(wxT("ColourDopplerApproaching"), &s, "yellow");
    m_settings.doppler_approaching_colour = wxColour(s);
    pConf->Read(wxT("ColourDopplerReceding"), &s, "cyan");
    m_settings.doppler_receding_colour = wxColour(s);
    pConf->Read(wxT("DeveloperMode"), &m_settings.developer_mode, false);
    pConf->Read(wxT("DrawingMethod"), &m_settings.drawing_method, 1);
    pConf->Read(wxT("GuardZoneDebugInc"), &m_settings.guard_zone_debug_inc, 0);
    pConf->Read(wxT("GuardZoneOnOverlay"), &m_settings.guard_zone_on_overlay, true);
    pConf->Read(wxT("OverlayStandby"), &m_settings.overlay_on_standby, true);
    pConf->Read(wxT("GuardZoneTimeout"), &m_settings.guard_zone_timeout, 30);
    pConf->Read(wxT("GuardZoneTransparency"), &m_settings.guard_zone_transparency, 40);
    pConf->Read(wxT("GuardZonesRenderStyle"), &m_settings.guard_zone_render_style, 0);
    pConf->Read(wxT("GuardZonesThreshold"), &m_settings.guard_zone_threshold, 5L);
    pConf->Read(wxT("IgnoreRadarHeading"), &m_settings.ignore_radar_heading, 0);
    pConf->Read(wxT("ShowExtremeRange"), &m_settings.show_extreme_range, false);
    pConf->Read(wxT("MenuAutoHide"), &m_settings.menu_auto_hide, 0);
    pConf->Read(wxT("PassHeadingToOCPN"), &m_settings.pass_heading_to_opencpn, false);
    pConf->Read(wxT("Refreshrate"), &v, 3);
    m_settings.refreshrate.Update(v);
    pConf->Read(wxT("ReverseZoom"), &m_settings.reverse_zoom, false);
    pConf->Read(wxT("ScanMaxAge"), &m_settings.max_age, 6);
    pConf->Read(wxT("Show"), &m_settings.show, true);
    pConf->Read(wxT("SkewFactor"), &m_settings.skew_factor, 1);
    pConf->Read(wxT("ThresholdBlue"), &m_settings.threshold_blue, 32);
    // Make room for BLOB_HISTORY_MAX history values
    m_settings.threshold_blue = MAX(m_settings.threshold_blue, BLOB_HISTORY_MAX + 1);
    pConf->Read(wxT("ThresholdGreen"), &m_settings.threshold_green, 100);
    pConf->Read(wxT("ThresholdRed"), &m_settings.threshold_red, 200);
    pConf->Read(wxT("TrailColourStart"), &s, "rgb(255,255,255)");
    m_settings.trail_start_colour = wxColour(s);
    pConf->Read(wxT("TrailColourEnd"), &s, "rgb(63,63,63)");
    m_settings.trail_end_colour = wxColour(s);
    pConf->Read(wxT("TrailsOnOverlay"), &m_settings.trails_on_overlay, false);
    pConf->Read(wxT("Transparency"), &v, DEFAULT_OVERLAY_TRANSPARENCY);
    m_settings.overlay_transparency.Update(v);
    pConf->Read(wxT("AIVDMtoO"), &m_settings.AIVDMtoO, 0);
    pConf->Read(wxT("TTMtoO"), &m_settings.TTMtoO, 1);
    m_settings.max_age = wxMax(wxMin(m_settings.max_age, MAX_AGE), MIN_AGE);

    SaveConfig();
    return true;
  }
  return false;
}

bool radar_pi::SaveConfig(void) {
  wxFileConfig* pConf = m_pconfig;
  if (pConf) {
    pConf->DeleteGroup(wxT("/Plugins/Radar"));
    pConf->SetPath(wxT("/Plugins/Radar"));

    pConf->Write(wxT("AlarmPosX"), m_settings.alarm_pos.x);
    pConf->Write(wxT("AlarmPosY"), m_settings.alarm_pos.y);
    pConf->Write(wxT("AlertAudioFile"), m_settings.alert_audio_file);
    pConf->Write(wxT("DeveloperMode"), m_settings.developer_mode);
    pConf->Write(wxT("DrawingMethod"), m_settings.drawing_method);
    pConf->Write(wxT("EnableCOGHeading"), m_settings.enable_cog_heading);
    pConf->Write(wxT("GuardZoneDebugInc"), m_settings.guard_zone_debug_inc);
    pConf->Write(wxT("GuardZoneOnOverlay"), m_settings.guard_zone_on_overlay);
    pConf->Write(wxT("OverlayStandby"), m_settings.overlay_on_standby);
    pConf->Write(wxT("GuardZoneTimeout"), m_settings.guard_zone_timeout);
    pConf->Write(wxT("GuardZoneTransparency"), m_settings.guard_zone_transparency);
    pConf->Write(wxT("GuardZonesRenderStyle"), m_settings.guard_zone_render_style);
    pConf->Write(wxT("GuardZonesThreshold"), m_settings.guard_zone_threshold);
    pConf->Write(wxT("IgnoreRadarHeading"), m_settings.ignore_radar_heading);
    pConf->Write(wxT("ShowExtremeRange"), m_settings.show_extreme_range);
    pConf->Write(wxT("MenuAutoHide"), m_settings.menu_auto_hide);
    pConf->Write(wxT("HeadingTimeout"), m_settings.heading_timeout);
    pConf->Write(wxT("PassHeadingToOCPN"), m_settings.pass_heading_to_opencpn);
    pConf->Write(wxT("RangeUnits"), (int)m_settings.range_units);
    pConf->Write(wxT("Refreshrate"), m_settings.refreshrate.GetValue());
    pConf->Write(wxT("ReverseZoom"), m_settings.reverse_zoom);
    pConf->Write(wxT("ScanMaxAge"), m_settings.max_age);
    pConf->Write(wxT("Show"), m_settings.show);
    pConf->Write(wxT("SkewFactor"), m_settings.skew_factor);
    pConf->Write(wxT("ThresholdBlue"), m_settings.threshold_blue);
    pConf->Write(wxT("ThresholdGreen"), m_settings.threshold_green);
    pConf->Write(wxT("ThresholdRed"), m_settings.threshold_red);
    pConf->Write(wxT("TrailColourStart"), m_settings.trail_start_colour.GetAsString());
    pConf->Write(wxT("TrailColourEnd"), m_settings.trail_end_colour.GetAsString());
    pConf->Write(wxT("TrailsOnOverlay"), m_settings.trails_on_overlay);
    pConf->Write(wxT("Transparency"), m_settings.overlay_transparency.GetValue());
    pConf->Write(wxT("VerboseLog"), g_verbose);
    pConf->Write(wxT("AISatARPAoffset"), m_settings.AISatARPAoffset);
    pConf->Write(wxT("ColourStrong"), m_settings.strong_colour.GetAsString());
    pConf->Write(wxT("ColourIntermediate"), m_settings.intermediate_colour.GetAsString());
    pConf->Write(wxT("ColourWeak"), m_settings.weak_colour.GetAsString());
    pConf->Write(wxT("ColourDopplerApproaching"), m_settings.doppler_approaching_colour.GetAsString());
    pConf->Write(wxT("ColourDopplerReceding"), m_settings.doppler_receding_colour.GetAsString());
    pConf->Write(wxT("ColourArpaEdge"), m_settings.arpa_colour.GetAsString());
    pConf->Write(wxT("ColourAISText"), m_settings.ais_text_colour.GetAsString());
    pConf->Write(wxT("ColourPPIBackground"), m_settings.ppi_background_colour.GetAsString());
    pConf->Write(wxT("RadarCount"), m_settings.radar_count);
    pConf->Write(wxT("DockSize"), m_settings.dock_size);
    pConf->Write(wxT("FixedHeadingValue"), m_settings.fixed_heading_value);
    pConf->Write(wxT("FixedHeading"), m_settings.fixed_heading);
    pConf->Write(wxT("FixedPosition"), m_settings.pos_is_fixed);
    pConf->Write(wxT("FixedLatValue"), m_settings.fixed_pos.lat);
    pConf->Write(wxT("FixedLonValue"), m_settings.fixed_pos.lon);
    pConf->Write(wxT("RadarDescription"), m_settings.radar_description_text);
    pConf->Write(wxT("TargetMixerAddress"), m_settings.target_mixer_address.to_string());
    pConf->Write(wxT("AIVDMtoO"), m_settings.AIVDMtoO);
    pConf->Write(wxT("TTMtoO"), m_settings.TTMtoO);
    for (int i = 0; i < GUARD_ZONES; i++) {
      pConf->Write(wxString::Format(wxT("Zone%dStartBearing"), i), m_guard_zone[i]->m_start_bearing);
      pConf->Write(wxString::Format(wxT("Zone%dEndBearing"), i), m_guard_zone[i]->m_end_bearing);
      pConf->Write(wxString::Format(wxT("Zone%dOuterRange"), i), m_guard_zone[i]->m_outer_range);
      pConf->Write(wxString::Format(wxT("Zone%dInnerRange"), i), m_guard_zone[i]->m_inner_range);
      pConf->Write(wxString::Format(wxT("Zone%dType"), i), (int)m_guard_zone[i]->m_type);
      pConf->Write(wxString::Format(wxT("Zone%dAlarmOn"), i), m_guard_zone[i]->m_alarm_on);
      pConf->Write(wxString::Format(wxT("Zone%dArpaOn"), i), m_guard_zone[i]->m_arpa_on);
    }

    for (int r = 0; r < (int)m_settings.radar_count; r++) {
      pConf->Write(wxString::Format(wxT("Radar%dType"), r), RadarTypeName[m_radar[r]->m_radar_type]);
      pConf->Write(wxString::Format(wxT("Radar%dLocationInfo"), r), m_radar[r]->GetRadarLocationInfo().to_string());
      pConf->Write(wxString::Format(wxT("Radar%dAddress"), r), m_radar[r]->m_radar_address.FormatNetworkAddress());
      pConf->Write(wxString::Format(wxT("Radar%dInterface"), r), m_radar[r]->GetRadarInterfaceAddress().FormatNetworkAddress());
      pConf->Write(wxString::Format(wxT("Radar%dRange"), r), m_radar[r]->m_range.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dRotation"), r), m_radar[r]->m_orientation.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dTransmit"), r), m_radar[r]->m_state.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dWindowShow"), r), m_settings.show_radar[r]);
      pConf->Write(wxString::Format(wxT("Radar%dWindowDock"), r), m_settings.dock_radar[r]);
      pConf->Write(wxString::Format(wxT("Radar%dControlShow"), r), m_settings.show_radar_control[r]);
      pConf->Write(wxString::Format(wxT("Radar%dTargetShow"), r), m_radar[r]->m_target_on_ppi.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dThreshold"), r), m_radar[r]->m_threshold.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dTrailsState"), r), (int)m_radar[r]->m_target_trails.GetState());
      pConf->Write(wxString::Format(wxT("Radar%dTrails"), r), m_radar[r]->m_target_trails.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dTrueTrailsMotion"), r), m_radar[r]->m_trails_motion.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dWindowPosX"), r), m_settings.window_pos[r].x);
      pConf->Write(wxString::Format(wxT("Radar%dWindowPosY"), r), m_settings.window_pos[r].y);
      pConf->Write(wxString::Format(wxT("Radar%dControlPosX"), r), m_settings.control_pos[r].x);
      pConf->Write(wxString::Format(wxT("Radar%dControlPosY"), r), m_settings.control_pos[r].y);
      pConf->Write(wxString::Format(wxT("Radar%dMainBangSize"), r), m_radar[r]->m_main_bang_size.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dAntennaForward"), r), m_radar[r]->m_antenna_forward.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dAntennaStarboard"), r), m_radar[r]->m_antenna_starboard.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dRangeAdjustment"), r), m_radar[r]->m_range_adjustment.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dRunTimeOnIdle"), r), m_radar[r]->m_timed_run.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dDopplerAutoTrack"), r), m_radar[r]->m_autotrack_doppler.GetValue());
      pConf->Write(wxString::Format(wxT("Radar%dMinContourLength"), r), m_radar[r]->m_min_contour_length);
      for (int i = 0; i < MAX_CHART_CANVAS; i++) {
        pConf->Write(wxString::Format(wxT("Radar%dOverlayCanvas%d"), r, i), m_radar[r]->m_overlay_canvas[i].GetValue());
      }
    }

    pConf->Flush();
    // LOG_VERBOSE(wxT("Saved settings"));

    if (m_settings.pos_is_fixed) {
      m_ownship = m_settings.fixed_pos;
      m_bpos_set = true;
      LOG_VERBOSE(wxT("GPS position is now fixed to m_ownship.lat= %f, m_ownship.lon = %f"), m_ownship.lat, m_ownship.lon);
    }
    return true;
  }

  return false;
}

// Positional Data passed from NMEA to plugin
void radar_pi::SetPositionFix(PlugIn_Position_Fix& pfix) {}

void radar_pi::SetPositionFixEx(PlugIn_Position_Fix_Ex& pfix) {
  wxCriticalSectionLocker lock(m_exclusive);

  time_t now = time(0);
  wxString info;
  if (m_var_source <= VARIATION_SOURCE_FIX && !wxIsNaN(pfix.Var) && (fabs(pfix.Var) > 0.0 || m_var == 0.0)) {
    if (m_var_source < VARIATION_SOURCE_FIX || fabs(pfix.Var - m_var) > 0.05) {
      LOG_VERBOSE(wxT("Position fix provides new magnetic variation %f"), pfix.Var);
      if (m_pMessageBox->IsShown()) {
        info = _("GPS");
        info << wxT(" ") << wxString::Format(wxT("%2.1f"), m_var);
        m_pMessageBox->SetVariationInfo(info);
      }
    }
    m_var = pfix.Var;
    m_var_source = VARIATION_SOURCE_FIX;
    m_var_timeout = now + WATCHDOG_TIMEOUT;
  }

  LOG_VERBOSE(wxT("SetPositionFixEx var=%f var_wd=%d"), pfix.Var, NOT_TIMED_OUT(now, m_var_timeout));

  if (!wxIsNaN(pfix.Sog)) {
    m_sog = pfix.Sog;
    LOG_VERBOSE(wxT("SOG from OpenCPN (%d)"), m_sog);
  }

  if (!wxIsNaN(pfix.Hdt)) {
    if (m_heading_source < HEADING_FIX_HDT) {
      LOG_VERBOSE(wxT("Heading source is now HDT from OpenCPN (%d->%d)"), m_heading_source, HEADING_FIX_HDT);
      m_heading_source = HEADING_FIX_HDT;
    }
    if (m_heading_source == HEADING_FIX_HDT) {
      m_hdt = pfix.Hdt;
      m_hdt_timeout = now + m_settings.heading_timeout;
    }
  } else if (!wxIsNaN(pfix.Hdm) && NOT_TIMED_OUT(now, m_var_timeout)) {
    if (m_heading_source < HEADING_FIX_HDM) {
      LOG_VERBOSE(wxT("Heading source is now HDM from OpenCPN + VAR (%d->%d)"), m_heading_source, HEADING_FIX_HDM);
      m_heading_source = HEADING_FIX_HDM;
    }
    if (m_heading_source == HEADING_FIX_HDM) {
      m_hdm = pfix.Hdm;
      m_hdt = pfix.Hdm + m_var;
      m_hdm_timeout = now + m_settings.heading_timeout;
    }
  } else if (!wxIsNaN(pfix.Cog) && m_settings.enable_cog_heading) {
    if (m_heading_source < HEADING_FIX_COG) {
      LOG_VERBOSE(wxT("Heading source is now COG from OpenCPN (%d->%d)"), m_heading_source, HEADING_FIX_COG);
      m_heading_source = HEADING_FIX_COG;
    }
    if (m_heading_source == HEADING_FIX_COG) {
      m_hdt = pfix.Cog;
      m_hdt_timeout = now + m_settings.heading_timeout;
    }
  }
  if (!wxIsNaN(pfix.Cog)) {
    UpdateCOGAvg(pfix.Cog);
  }
  if (TIMED_OUT(now, m_cog_timeout)) {
    m_cog_timeout = now + m_COGAvgSec;
    m_cog = m_COGAvg;
  }
  if (pfix.FixTime <= 0 || TIMED_OUT(now, pfix.FixTime + WATCHDOG_TIMEOUT) || pfix.FixTime > now) {
    return;
  }
  if (pfix.Lat > 90. || pfix.Lat < -90. || pfix.Lon < -180. || pfix.Lon > 180. || isnan(pfix.Lon) || isnan(pfix.Lat)) {
    LOG_INFO(wxT(" **error wrong position from opencpn pfix.Lat=%f, pfix.Lon=%f"), pfix.Lat, pfix.Lon);
    return;
  }
  ExtendedPosition GPS_position;

  GPS_position.pos.lat = pfix.Lat;
  GPS_position.pos.lon = pfix.Lon;
  GPS_position.time = wxGetUTCTimeMillis();
  GPS_position.dlat_dt = 0.;
  GPS_position.dlon_dt = 0.;
  GPS_position.sd_speed_kn = 0.;

  if (!m_bpos_set) {
    LOG_VERBOSE(wxT("GPS position is now known m_ownship.lat= %f, m_ownship.lon = %f"), GPS_position.pos.lat, GPS_position.pos.lon);
  }
  m_bpos_set = true;
  m_bpos_timestamp = now;

  if (IsBoatPositionValid()) {
    if (!m_predicted_position_initialised) {
      m_expected_position = GPS_position;
      m_last_fixed = GPS_position;
      m_expected_position.dlat_dt = 0.;
      m_expected_position.dlon_dt = 0.;
      m_expected_position.speed_kn = 0.;
      m_predicted_position_initialised = true;
    }

    m_GPS_filter->Predict(&m_last_fixed, &m_expected_position);         // update expected position based on previous positions
    m_GPS_filter->Update_P();                                           // update error covariance matrix
    m_GPS_filter->SetMeasurement(&GPS_position, &m_expected_position);  // improve expected postition with GPS

    // check validity of this position
    if (m_expected_position.pos.lat > 90. || m_expected_position.pos.lat < -90. || m_expected_position.pos.lon < -180. ||
        m_expected_position.pos.lat > 180. || isnan(m_expected_position.pos.lat) || isnan(m_expected_position.pos.lon)) {
      // if not valid, reset the Kalman filter
      LOG_INFO(wxT("** error in position, GPSfilter reset lat=%f, lon=%f"), m_expected_position.pos.lat,
               m_expected_position.pos.lon);
      m_expected_position = GPS_position;
      m_last_fixed = GPS_position;
      m_expected_position.dlat_dt = 0.;
      m_expected_position.dlon_dt = 0.;
      m_expected_position.speed_kn = 0.;
      m_predicted_position_initialised = true;
    }
    // Now set the expected position from the Kalmanfilter as the boat position
    m_ownship = m_expected_position.pos;
    m_last_fixed = m_expected_position;
  }
}

void radar_pi::UpdateCOGAvg(double cog) {
  // This is a straight copy (except for formatting) of the code in
  // OpenCPN/src/chart1.cpp MyFrame::PostProcessNNEA
  if (m_COGAvgSec > 0) {
    //    Make a hole
    for (int i = m_COGAvgSec - 1; i > 0; i--) {
      m_COGTable[i] = m_COGTable[i - 1];
    }
    m_COGTable[0] = cog;

    double sum = 0., count = 0;
    for (int i = 0; i < m_COGAvgSec; i++) {
      double adder = m_COGTable[i];
      if (wxIsNaN(adder)) {
        continue;
      }
      if (fabs(adder - m_COGAvg) > 180.) {
        if ((adder - m_COGAvg) > 0.) {
          adder -= 360.;
        } else {
          adder += 360.;
        }
      }

      sum += adder;
      count++;
    }
    sum /= count;

    sum = MOD_DEGREES_FLOAT(sum);
    m_COGAvg = sum;
  } else {
    m_COGAvg = cog;
  }
}

void radar_pi::SetPluginMessage(wxString& message_id, wxString& message_body) {
  static const wxString WMM_VARIATION_BOAT = wxString(_T("WMM_VARIATION_BOAT"));
  wxString info;
  if (message_id.Cmp(WMM_VARIATION_BOAT) == 0) {
    wxJSONReader reader;
    wxJSONValue message;
    if (!reader.Parse(message_body, &message)) {
      wxCriticalSectionLocker lock(m_exclusive);
      wxJSONValue defaultValue(360);
      double variation = message.Get(_T("Decl"), defaultValue).AsDouble();

      if (variation != 360.0) {
        if (m_var_source != VARIATION_SOURCE_WMM) {
          LOG_VERBOSE(wxT("WMM plugin provides new magnetic variation %f"), variation);
        }
        m_var = variation;
        m_var_source = VARIATION_SOURCE_WMM;
        m_var_timeout = time(0) + WATCHDOG_TIMEOUT;
        if (m_pMessageBox->IsShown()) {
          info = _("WMM");
          info << wxT(" ") << wxString::Format(wxT("%2.1f"), m_var);
          m_pMessageBox->SetVariationInfo(info);
        }
      }
    }
  } else if (message_id == wxS("AIS") || m_ais_in_arpa_zone.size() > 0) {
    // Check for ARPA targets
    bool arpa_is_present = false;
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      if (m_arpa->GetTargetCount() > 0) {
        arpa_is_present = true;
        break;
      }
    }
    if (arpa_is_present) {
      wxJSONReader reader;
      wxJSONValue message;
      if (!reader.Parse(message_body, &message)) {
        wxJSONValue defaultValue(999);
        long json_ais_mmsi = message.Get(_T("mmsi"), defaultValue).AsLong();
        if (json_ais_mmsi > 200000000) {  // Neither ARPA targets nor SAR_aircraft
          wxJSONValue defaultValue("90.0");
          double f_AISLat = wxAtof(message.Get(_T("lat"), defaultValue).AsString());
          double f_AISLon = wxAtof(message.Get(_T("lon"), defaultValue).AsString());

          // Rectangle around own ship to look for AIS targets.
          double d_side = m_arpa_max_range / 1852.0 / 60.0;
          if (f_AISLat < (m_ownship.lat + d_side) && f_AISLat > (m_ownship.lat - d_side) &&
              f_AISLon < (m_ownship.lon + d_side * 2) && f_AISLon > (m_ownship.lon - d_side * 2)) {
            bool updated = false;
            for (size_t i = 0; i < m_ais_in_arpa_zone.size(); i++) {  // Check for existing mmsi
              if (m_ais_in_arpa_zone[i].ais_mmsi == json_ais_mmsi) {
                m_ais_in_arpa_zone[i].ais_time_upd = time(0);
                m_ais_in_arpa_zone[i].ais_lat = f_AISLat;
                m_ais_in_arpa_zone[i].ais_lon = f_AISLon;
                updated = true;
                break;
              }
            }
            if (!updated) {  // Add a new target to the list
              AisArpa m_new_ais_target;
              m_new_ais_target.ais_mmsi = json_ais_mmsi;
              m_new_ais_target.ais_time_upd = time(0);
              m_new_ais_target.ais_lat = f_AISLat;
              m_new_ais_target.ais_lon = f_AISLon;
              m_ais_in_arpa_zone.push_back(m_new_ais_target);
            }
          }
        }
      }
    }
    // Delete > 3 min old AIS items or at once if no active ARPA
    if (m_ais_in_arpa_zone.size() > 0) {
      for (size_t i = 0; i < m_ais_in_arpa_zone.size(); i++) {
        if (m_ais_in_arpa_zone[i].ais_mmsi > 0 && (time(0) - m_ais_in_arpa_zone[i].ais_time_upd > 3 * 60 || !arpa_is_present)) {
          m_ais_in_arpa_zone.erase(m_ais_in_arpa_zone.begin() + i);
          m_arpa_max_range = BASE_ARPA_DIST;  // Renew AIS search area
        }
      }
    }
  }
}

bool radar_pi::FindAIS_at_arpaPos(const GeoPosition& pos, const double& arpa_dist) {
  m_arpa_max_range = MAX(arpa_dist + 200, m_arpa_max_range);  // For AIS search area
  if (m_ais_in_arpa_zone.size() < 1) return false;
  bool hit = false;
  // Default 50 >> look 100 meters around + 4% of distance to target
  double offset = (double)m_settings.AISatARPAoffset;
  double dist2target = (4.0 / 100) * arpa_dist;
  offset += dist2target;
  offset = offset / 1852. / 60.;
  for (size_t i = 0; i < m_ais_in_arpa_zone.size(); i++) {
    if (m_ais_in_arpa_zone[i].ais_mmsi != 0) {  // Avtive post
      if (pos.lat + offset > m_ais_in_arpa_zone[i].ais_lat && pos.lat - offset < m_ais_in_arpa_zone[i].ais_lat &&
          pos.lon + (offset * 1.75) > m_ais_in_arpa_zone[i].ais_lon && pos.lon - (offset * 1.75) < m_ais_in_arpa_zone[i].ais_lon) {
        hit = true;
        break;
      }
    }
  }
  return hit;
}

//*****************************************************************************************************
void radar_pi::CacheSetToolbarToolBitmaps() {
  if (m_toolbar_button == m_sent_toolbar_button) {
    return;  // no change needed
  }

  wxString icon;

  switch (m_toolbar_button) {
    case TB_NONE:
    case TB_HIDDEN:
      icon = m_shareLocn + wxT("radar_hidden.svg");
      break;

    case TB_SEEN:
      icon = m_shareLocn + wxT("radar_seen.svg");
      break;

    case TB_STANDBY:
      icon = m_shareLocn + wxT("radar_standby.svg");
      break;

    case TB_SEARCHING:
      icon = m_shareLocn + wxT("radar_searching.svg");
      break;

    case TB_ACTIVE:
      icon = m_shareLocn + wxT("radar_active.svg");
      break;
  }
  SetToolbarToolBitmapsSVG(m_tool_id, icon, icon, icon);
  SetToolbarItemState(m_tool_id, true);
  m_sent_toolbar_button = m_toolbar_button;
}

/*
   SetNMEASentence is used to speed up rotation and variation
   detection if SetPositionEx() is not called very often. This will
   be the case if you have a high speed heading sensor (for instance, 2 to 20
   Hz)
   but only a 1 Hz GPS update.
*/

void radar_pi::SetNMEASentence(wxString& sentence) {
  m_NMEA0183 << sentence;
  time_t now = time(0);
  double hdm = nan("");
  double hdt = nan("");
  double var;

  LOG_RECEIVE(wxT("SetNMEASentence %s"), sentence.c_str());

  if (m_NMEA0183.PreParse()) {
    if (m_NMEA0183.LastSentenceIDReceived == _T("HDG") && m_NMEA0183.Parse()) {
      if (!wxIsNaN(m_NMEA0183.Hdg.MagneticVariationDegrees)) {
        if (m_NMEA0183.Hdg.MagneticVariationDirection == East) {
          var = +m_NMEA0183.Hdg.MagneticVariationDegrees;
        } else {
          var = -m_NMEA0183.Hdg.MagneticVariationDegrees;
        }
        if (fabs(var - m_var) >= 0.05 && m_var_source <= VARIATION_SOURCE_NMEA) {
          //        LOG_INFO(wxT("NMEA provides new magnetic variation %f from %s"), var, sentence.c_str());
          m_var = var;
          m_var_source = VARIATION_SOURCE_NMEA;
          m_var_timeout = now + WATCHDOG_TIMEOUT;
          wxString info = _("NMEA");
          info << wxT(" ") << wxString::Format(wxT("%2.1f"), m_var);
          m_pMessageBox->SetVariationInfo(info);
        }
      }

      if (!wxIsNaN(m_NMEA0183.Hdg.MagneticSensorHeadingDegrees)) {
        hdm = m_NMEA0183.Hdg.MagneticSensorHeadingDegrees;
      }
    } else if (m_NMEA0183.LastSentenceIDReceived == _T("HDM") && m_NMEA0183.Parse() && !wxIsNaN(m_NMEA0183.Hdm.DegreesMagnetic)) {
      hdm = m_NMEA0183.Hdm.DegreesMagnetic;
    } else if (m_NMEA0183.LastSentenceIDReceived == _T("HDT") && m_NMEA0183.Parse() && !wxIsNaN(m_NMEA0183.Hdt.DegreesTrue)) {
      hdt = m_NMEA0183.Hdt.DegreesTrue;
    }
  }

  if (!wxIsNaN(hdt)) {
    if (m_heading_source < HEADING_NMEA_HDT) {
      //   LOG_INFO(wxT("Heading source is now HDT %d from NMEA %s (%d->%d)"), m_hdt, sentence.c_str(),
      //   m_heading_source,
      //           HEADING_NMEA_HDT);    Crashes!!!
      m_heading_source = HEADING_NMEA_HDT;
    }
    if (m_heading_source == HEADING_NMEA_HDT) {
      m_hdt = hdt;
      m_hdt_timeout = now + m_settings.heading_timeout;
    }
  } else if (!wxIsNaN(hdm) && NOT_TIMED_OUT(now, m_var_timeout)) {
    if (m_heading_source < HEADING_NMEA_HDM) {
      //   LOG_INFO(wxT("Heading source is now HDM %f + VAR %f from NMEA %s (%d->%d)"), hdm, m_var, sentence.c_str(),
      //            m_heading_source, HEADING_NMEA_HDT);
      m_heading_source = HEADING_NMEA_HDM;
    }
    if (m_heading_source == HEADING_NMEA_HDM) {
      m_hdm = hdm;
      m_hdt = hdm + m_var;
      m_hdm_timeout = now + m_settings.heading_timeout;
    }
  }
}

void radar_pi::SetCursorLatLon(double lat, double lon) {
  m_cursor_pos.lat = lat;
  m_cursor_pos.lon = lon;
}

void radar_pi::SetColorScheme(PI_ColorScheme cs) {
  m_color_scheme = cs;

  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    if (m_radar[r]) {
      if (m_radar[r]->m_control_dialog) {
        DimeRadarWindow(m_radar[r]->m_control_dialog);
      }
      if (m_radar[r]->m_radar_panel) {
        DimeRadarWindow(m_radar[r]->m_radar_panel);
      }
      // Recompute radar colors with new brightness for color scheme
      m_radar[r]->ComputeColourMap();
    }
  }

  if (m_pMessageBox) {
    DimeRadarWindow(m_pMessageBox);
  }
}

/**
 * Find the radar with the smallest range that is able to see this target
 *
 * Returns NULL if there is no valid radar.
 */
RadarInfo *radar_pi::FindBestRadarForTarget(const GeoPosition &position) {
  int best_range = INT_MAX;
  RadarInfo *best_radar = NULL;

  int range;
  GeoPosition radar_position;
  for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
    if (m_radar[r] &&                          // Radar is valid
        m_radar[r]->m_state.GetValue() == RADAR_TRANSMIT &&          // Is transmitting
        ((range = m_radar[r]->m_actual_range_meters) < best_range) &&  // Best range in meters
        m_radar[r]->GetRadarPosition(&radar_position) &&             // Get position
                      // allow some room for target size, convert to meters
        local_distance(radar_position, position) * 1852. < (double)range * 0.985) {  // Is in range
      best_range = (int) range;
      best_radar = m_radar[r];
    }
  }
  return best_radar;
}

// Following done by Copylot
//RadarInfo *radar_pi::FindBestRadarForTarget(const GeoPosition &position) {
//  // Find the transmitting radar with the smallest range that can see the given position.
//  // Thread-safety: lock each RadarInfo's critical section while reading its state/fields.
//  int best_range = INT_MAX;
//  RadarInfo *best_radar = nullptr;
//  GeoPosition radar_position;
//
//  // Use the configured radar count rather than the full RADARS constant.
//  size_t radar_count = M_SETTINGS.radar_count;
//  for (size_t r = 0; r < radar_count; r++) {
//    RadarInfo *ri = m_radar[r];
//    if (!ri) {
//      continue;
//    }
//
//    // Protect access to radar fields that may be modified by other threads.
//    wxCriticalSectionLocker lock(ri->m_exclusive);
//
//    // Only consider transmitting radars.
//    if (ri->m_state.GetValue() != RADAR_TRANSMIT) {
//      continue;
//    }
//
//    // Defensive: ensure range is valid.
//    int range = ri->m_actual_range_meters;
//    if (range <= 0) {
//      continue;
//    }
//
//    // If this radar already has a larger or equal range than the best found, skip it.
//    if (range >= best_range) {
//      continue;
//    }
//
//    // Get radar geographic position (may depend on the locked members)
//    if (!ri->GetRadarPosition(&radar_position)) {
//      continue;
//    }
//
//    // Compute distance from radar to target (local_distance returns nautical miles).
//    double dist_nm = local_distance(radar_position, position);
//    if (isnan(dist_nm)) {
//      continue;
//    }
//
//    double dist_m = dist_nm * 1852.0;
//
//    // Allow a small safety margin when checking if target is in range.
//    if (dist_m < static_cast<double>(range) * 0.99) {
//      best_range = range;
//      best_radar = ri;
//    }
//  }

 /* return best_radar;
}*/

bool radar_pi::MouseEventHook(wxMouseEvent &event) {
  if (event.LeftDown()) {
    for (size_t r = 0; r < M_SETTINGS.radar_count; r++) {
      m_radar[r]->SetMousePosition(m_cursor_pos);
    }
  }
  if (event.RightDown()) {
    m_right_click_pos = m_cursor_pos;
  }
  return false;
}

void radar_pi::logBinaryData(const wxString& what, const uint8_t* data, int size) {
  wxString explain;
  int i = 0;
  explain.Alloc(size * 3 + 50);
  explain += wxT("");
  explain += what;
  explain += wxString::Format(wxT(" %d bytes: "), size);
  for (i = 0; i < size; i++) {
    if (i % 16 == 0) {
      explain += wxString::Format(wxT(" \n %3d    "), i);
    } else if (i % 8 == 0) {
      explain += wxString::Format(wxT("  "), i);
    }
    explain += wxString::Format(wxT(" %02X"), data[i]);
  }
  LOG_INFO(explain);
}

bool radar_pi::IsRadarOnScreen(int radar) {
  return m_settings.show && (m_settings.show_radar[radar] || m_radar[radar]->GetOverlayCanvasIndex() > -1);
}


 PLUGIN_END_NAMESPACE

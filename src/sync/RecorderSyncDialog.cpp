// SPDX-License-Identifier: GPL-2.0-or-later
#include "RecorderSyncDialog.h"
#include "RecorderSync.h"
#include "../ProjectWindow.h"
#include "../TrackPanel.h"
#include "../export/ExportStems.h"
#include "../toolbars/OperationsToolBar.h"
#include "ClipSegment.h"
#include "Project.h"
#include "ProjectHistory.h"
#include "ViewInfo.h"
#include "WaveClip.h"
#include "WaveTrack.h"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/checklst.h>
#include <wx/choice.h>
#include <wx/dcbuffer.h>
#include <wx/dialog.h>
#include <wx/msgdlg.h>
#include <wx/panel.h>
#include <wx/progdlg.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/slider.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <utility>

namespace
{
using namespace RecorderSync;

wxString Number(Frame value)
{
   return wxString::Format("%lld", value);
}

wxString Time(Frame frame, int rate)
{
   const auto t = std::abs(frame) / rate;
   return wxString::Format("%s%lld:%02lld:%02lld", frame < 0 ? "-" : "", t / 3600, t / 60 % 60,
                           t % 60);
}

struct Guide {
   WaveTrack *track;
   size_t channel;
   wxString label;
};

// Read a single channel, including negative timeline positions and gaps.
// Keep the underlying block alive between adjacent reads. Previously
// corrected clips are viewed on the same sample grid as stem export.
Source MakeSource(const Guide &guide)
{
   auto *track = &guide.track->GetChannel(guide.channel)->GetTrack();
   const int rate = int(guide.track->GetRate());
   using Hold = std::optional<AudioSegmentSampleView>;
   return {std::llround(guide.track->GetStartTime() * rate),
           std::llround(guide.track->GetEndTime() * rate),
           [track, rate, held = std::make_shared<Hold>()](Frame pos, size_t n, float *out) {
              std::fill_n(out, n, 0.f);
              for (const auto &clip : track->GetClips()) {
                 const auto begin = std::llround(clip->GetPlayStartTime() * rate);
                 const auto end = std::llround(clip->GetPlayEndTime() * rate);
                 const auto a = std::max(pos, begin), b = std::min(pos + Frame(n), end);
                 if (a >= b)
                    continue;
                 float *dest = out + (a - pos);
                 const auto count = size_t(b - a);
                 if (clip->GetStretchRatio() == 1.) {
                    auto view = clip->GetSampleView(0, sampleCount{a - begin}, count);
                    view.Copy(dest, count);
                    held->emplace(std::move(view));
                 } else {
                    ClipSegment segment{*clip, double(a - begin) / rate,
                                        PlaybackDirection::forward};
                    segment.GetFloats(&dest, count);
                 }
              }
              for (size_t i = 0; i < n; ++i)
                 if (!std::isfinite(out[i]))
                    out[i] = 0;
           }};
}

class WaveReview final : public wxPanel
{
   struct Row {
      wxString title;
      bool moving, guide;
      Samples audio;
   };
   std::vector<Row> rows;
   int radius{1};
   int dragRow{-1}, origin{}, delta{};
   bool both{};
   int Width() const { return std::max(1, GetClientSize().x); }
   int Height() const { return std::max(1, GetClientSize().y); }
   int Lane(int y) const
   {
      return std::clamp(y * int(rows.size()) / Height(), 0, int(rows.size()) - 1);
   }

   void Paint()
   {
      wxAutoBufferedPaintDC dc(this);
      dc.SetBackground(wxBrush(wxColour(49, 49, 49)));
      dc.Clear();
      const int w = Width(), h = Height();
      for (int r = 0; r < int(rows.size()); ++r) {
         const auto &row = rows[r];
         const int top = r * h / int(rows.size()), bottom = (r + 1) * h / int(rows.size());
         const int mid = (top + bottom) / 2;
         const int shift =
            dragRow >= 0 && (both || row.moving == rows[dragRow].moving) ? delta : 0;
         dc.SetPen(wxPen(wxColour(100, 100, 100)));
         dc.DrawLine(0, mid, w, mid);
         dc.DrawLine(0, top, w, top);
         const auto &v = row.audio;
         const auto peak = std::max_element(
            v.begin(), v.end(), [](float a, float b) { return std::abs(a) < std::abs(b); });
         const auto scale = (bottom - top) * .44 / std::max(1.e-10, double(std::abs(*peak)));
         const wxColour color = row.moving ? wxColour(122, 205, 235) : wxColour(255, 158, 50);
         dc.SetPen(wxPen(color));
         dc.SetBrush(wxBrush(color));
         if (int(v.size()) <= w) {
            wxPoint prev;
            for (int i = 0; i < int(v.size()); ++i) {
               const wxPoint p(shift + int(std::lround(double(i) * w / (2 * radius))),
                               mid - int(std::lround(v[i] * scale)));
               if (i)
                  dc.DrawLine(prev, p);
               if (w > 4 * int(v.size()))
                  dc.DrawCircle(p, 2);
               prev = p;
            }
         } else {
            for (int x = 0; x < w; ++x) {
               const auto a = v.begin() + size_t(x) * (2 * radius) / w;
               const auto b = v.begin() + size_t(x + 1) * (2 * radius) / w;
               const auto mm = std::minmax_element(a, b);
               dc.DrawLine(x + shift, mid - int(*mm.second * scale), x + shift,
                           mid - int(*mm.first * scale) + 1);
            }
         }
         dc.SetTextForeground(wxColour(245, 245, 245));
         dc.SetTextBackground(wxColour(49, 49, 49));
         dc.SetBackgroundMode(wxSOLID);
         dc.DrawText((row.guide ? wxString("* ") : wxString("  ")) + row.title, 4, top + 1);
      }
      dc.SetPen(wxPen(wxColour(249, 246, 210)));
      dc.DrawLine(w / 2, 0, w / 2, h);
   }

 public:
   std::function<void(bool, bool, Frame)> move;
   std::function<void(int)> zoom;

   explicit WaveReview(wxWindow *parent) : wxPanel(parent)
   {
      SetBackgroundStyle(wxBG_STYLE_PAINT);
      SetMinSize(FromDIP(wxSize(430, 230)));
      Bind(wxEVT_PAINT, [this](wxPaintEvent &) { Paint(); });
      Bind(wxEVT_SIZE, [this](wxSizeEvent &e) {
         Refresh(false);
         e.Skip();
      });
      Bind(wxEVT_MOUSEWHEEL,
           [this](wxMouseEvent &e) { zoom(e.GetWheelRotation() > 0 ? -1 : 1); });
      Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
         if (rows.empty())
            return;
         origin = e.GetX();
         dragRow = Lane(e.GetY());
         both = e.ShiftDown();
         CaptureMouse();
      });
      Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) {
         dragRow = -1;
         delta = 0;
         Refresh(false);
      });
      Bind(wxEVT_MOTION, [this](wxMouseEvent &e) {
         if (dragRow < 0)
            return;
         delta = e.GetX() - origin;
         Refresh(false);
      });
      Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &e) {
         if (dragRow < 0)
            return;
         const auto moving = rows[dragRow].moving;
         const int distance = e.GetX() - origin;
         const int pixels = std::abs(distance) < 3 ? origin - Width() / 2 : -distance;
         dragRow = -1;
         delta = 0;
         if (HasCapture())
            ReleaseMouse();
         move(moving, both, std::llround(double(pixels) * 2 * radius / Width()));
      });
   }

   void Clear()
   {
      rows.clear();
      Refresh(false);
   }
   void Load(const Guide &a, const Guide &b, Point center, int halfWidth)
   {
      rows.clear();
      radius = halfWidth;
      for (const auto *g : {&a, &b}) {
         const bool moving = g == &b;
         const auto start = (moving ? center.moving : center.fixed) - radius;
         for (size_t i = 0; i < g->track->NChannels(); ++i) {
            const auto side = g->track->NChannels() == 1 ? "" : (i == 0 ? "  L" : "  R");
            Row row{g->track->GetName() + side, moving, g->channel == i,
                    Samples(2 * radius + 1)};
            MakeSource({g->track, i, {}}).read(start, row.audio.size(), row.audio.data());
            rows.push_back(std::move(row));
         }
      }
      Refresh(false);
   }
};

class SyncDialog final : public wxDialog
{
   AudacityProject &project;
   std::vector<WaveTrack *> tracks, followers;
   std::vector<Guide> guides;
   std::array<wxChoice *, 2> choose{};
   wxChoice *zoom{}, *scope{};
   wxCheckListBox *linked{};
   wxListBox *hits{};
   wxCheckBox *clock{};
   wxSpinCtrl *search{};
   wxSlider *timeline{};
   Frame lastShift{};
   wxButton *apply{}, *skip{}, *jump{}, *analyze{};
   wxTextCtrl *fixed{}, *moving{}, *extra{};
   wxStaticText *status{}, *details{}, *warning{};
   WaveReview *review{};
   Point center;
   Mapping fit;
   std::vector<Point> points;
   std::vector<Frame> boundaries;
   size_t nextJump{};
   int rate{48000};
   static constexpr int margin = 5;
   const Guide &A() const { return guides[choose[0]->GetSelection()]; }
   const Guide &B() const { return guides[choose[1]->GetSelection()]; }
   Frame Begin() const { return std::llround(A().track->GetStartTime() * rate); }
   Frame End() const { return std::llround(A().track->GetEndTime() * rate); }
   int Radius() const
   {
      const int values[] = {32, 128, 512, 2048, 8192, rate, rate * 5};
      return values[zoom->GetSelection()];
   }
   Frame Extra() const
   {
      Frame v{};
      return extra->GetValue().ToLongLong(&v) && std::abs(double(v)) <= 86400. * rate ? v : 0;
   }
   bool Valid() const
   {
      return A().track != B().track && A().track->GetRate() == B().track->GetRate() &&
             rate >= 8000 && rate <= 384000;
   }
   void Message(const wxString &msg)
   {
      wxMessageBox(msg, XO("Sync Recorders").Translation(), wxOK | wxICON_INFORMATION, this);
   }
   wxStaticText *Label(wxSizer *s, const wxString &text, int grow = 0)
   {
      auto *l = new wxStaticText(this, wxID_ANY, text, wxDefaultPosition, wxDefaultSize,
                                 wxST_NO_AUTORESIZE);
      s->Add(l, grow, wxALIGN_CENTER_VERTICAL | wxRIGHT, margin);
      return l;
   }
   template <typename Fn> wxButton *Button(wxSizer *s, const wxString &text, Fn fn)
   {
      auto *b =
         new wxButton(this, wxID_ANY, text, wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
      s->Add(b, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, margin);
      b->Bind(wxEVT_BUTTON, [fn](wxCommandEvent &) { fn(); });
      return b;
   }
   wxTextCtrl *Field(wxSizer *s, int width)
   {
      auto *v = new wxTextCtrl(this, wxID_ANY, "0", wxDefaultPosition,
                               FromDIP(wxSize(width, -1)), wxTE_PROCESS_ENTER | wxTE_RIGHT);
      s->Add(v, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, margin);
      return v;
   }
   void Zoom(int direction)
   {
      zoom->SetSelection(std::clamp(zoom->GetSelection() + direction, 0, 6));
      Draw();
   }
   void Draw()
   {
      fixed->ChangeValue(Number(center.fixed));
      moving->ChangeValue(Number(center.moving));
      const double fraction =
         double(center.fixed - Begin()) / std::max<Frame>(1, End() - Begin());
      timeline->SetValue(int(std::lround(std::clamp(fraction, 0., 1.) * 10000)));
      if (Valid())
         review->Load(A(), B(), center, Radius());
      else
         review->Clear();
      Summary();
   }
   bool ReadCenters()
   {
      Point input;
      if (!fixed->GetValue().ToLongLong(&input.fixed) ||
          !moving->GetValue().ToLongLong(&input.moving) ||
          std::abs(double(input.fixed)) > 1.e13 || std::abs(double(input.moving)) > 1.e13) {
         Message(XO("Enter both sample positions as whole numbers.").Translation());
         return false;
      }
      center = input;
      return true;
   }
   void ResetGuides()
   {
      rate = int(A().track->GetRate());
      points.clear();
      boundaries.clear();
      linked->Clear();
      followers.clear();
      for (auto *track : tracks)
         if (track != A().track && track != B().track) {
            followers.push_back(track);
            linked->Append(track->GetName());
         }
      scope->Clear();
      scope->Append(XO("Whole track").Translation());
      for (const auto &clip : B().track->GetClips())
         boundaries.push_back(std::llround(clip->GetPlayStartTime() * rate));
      std::sort(boundaries.begin(), boundaries.end());
      for (size_t i = 1; i < boundaries.size(); ++i)
         scope->Append(XO("From clip at %s").Format(Number(boundaries[i])).Translation());
      scope->SetSelection(0);
      clock->Enable();
      lastShift = 0;
      extra->ChangeValue("0");
      const auto pos = std::llround(ViewInfo::Get(project).selectedRegion.t0() * rate);
      center.fixed = std::clamp(pos, Begin(), End());
      center.moving = center.fixed - Begin() + std::llround(B().track->GetStartTime() * rate);
      Refit();
      Draw();
   }
   void Summary()
   {
      Frame shift{};
      const bool offsetOK =
         extra->GetValue().ToLongLong(&shift) && std::abs(double(shift)) <= 86400. * rate;
      const bool pair = Valid();
      const bool restart = scope->GetSelection() > 0;
      const bool ok = pair && offsetOK && (fit.reliable || (points.empty() && shift)) &&
                      fit.jumps.empty() && (!restart || !clock->GetValue());
      apply->Enable(ok);
      analyze->Enable(pair && !restart);
      jump->Enable(!fit.jumps.empty());
      const auto error = fit.residual(center) + Extra();
      details->SetLabel(wxString::Format("%d Hz    |    %s    |    Center error  %+.2f samples",
                                         rate, Time(center.fixed, rate), error));
      const auto length =
         std::llround((B().track->GetEndTime() - B().track->GetStartTime()) * rate);
      const auto pinned =
         std::count_if(points.begin(), points.end(), [](auto p) { return p.manual; });
      const auto used = std::count_if(points.begin(), points.end(),
                                      [](auto p) { return !p.excluded && !p.manual; });
      status->SetLabel(wxString::Format("Shift at zero  %+.2f samples    |    Duration  %+.4f "
                                        "ppm  (%+lld samples)    |    %d hits, %d pins",
                                        fit.intercept + Extra(), (fit.slope - 1) * 1.e6,
                                        std::llround((fit.slope - 1) * length), int(used),
                                        int(pinned)));
      wxString msg;
      if (!pair)
         msg = XO("Choose two different tracks at the same sample rate.").Translation();
      else if (!offsetOK)
         msg = XO("Enter a signed shift in samples, up to 24 hours.").Translation();
      else if (!fit.jumps.empty()) {
         const auto &j = fit.jumps[nextJump % fit.jumps.size()];
         msg = wxString::Format("Timing jump  %s to %s    |    Moving minus fixed  %+lld "
                                "samples    |    Review before applying",
                                Time(j.left, rate), Time(j.right, rate), j.delta);
      } else if (!points.empty() && !fit.reliable)
         msg = XO("No reliable fit. Pin one hit for a shift or two distant hits for clock "
                  "correction.")
                  .Translation();
      else if (restart)
         msg =
            XO("Only clips starting at or after the chosen boundary will move.").Translation();
      else if (points.empty())
         msg = XO("Analyze both guides, pin matching peaks, or enter a shift.").Translation();
      else
         msg = XO("The moving guide and checked tracks will change together. Positive shifts "
                  "move later.")
                  .Translation();
      warning->SetLabel(msg);
   }
   void Refit()
   {
      std::stable_sort(points.begin(), points.end(),
                       [](auto a, auto b) { return a.fixed < b.fixed; });
      fit = RecorderSync::Fit(points, rate, clock->GetValue());
      // A few matches clustered in one song cannot establish a show-wide rate.
      if (clock->GetValue() && points.size() > 1 &&
          std::count_if(points.begin(), points.end(), [](auto p) { return p.manual; }) < 2) {
         const auto src = MakeSource(B());
         const auto span = std::min<double>(End(), fit.map(src.end)) -
                           std::max<double>(Begin(), fit.map(src.begin));
         auto automatic = points;
         automatic.erase(
            std::remove_if(automatic.begin(), automatic.end(), [](auto p) { return p.manual; }),
            automatic.end());
         const auto check =
            automatic.size() == points.size() ? fit : RecorderSync::Fit(automatic, rate, true);
         double first = End(), last = Begin();
         for (const auto &p : automatic)
            if (!p.excluded && std::abs(check.residual(p)) <= .0015 * rate) {
               first = std::min<double>(first, p.fixed);
               last = std::max<double>(last, p.fixed);
            }
         if (span <= 0 || last - first < span * .5)
            fit.reliable = false;
      }
      nextJump = 0;
      hits->Clear();
      for (auto p : points) {
         const auto residual = fit.residual(p);
         const auto tag = p.excluded                          ? "skip"
                          : p.manual                          ? "pin"
                          : std::abs(residual) > rate * .0015 ? "?"
                                                              : "";
         hits->Append(wxString::Format("%s    %+.1f   %s", Time(p.fixed, rate), residual, tag));
      }
      skip->Enable(false);
      Summary();
   }

   void Visit(int index)
   {
      if (index < 0 || index >= int(points.size()))
         return;
      hits->SetSelection(index);
      skip->Enable(true);
      center = points[index];
      // Both sides show their original samples. Center the proposed match,
      // leaving the measured residual visible for fine adjustment.
      if (fit.reliable)
         center.moving = std::llround((center.fixed - fit.intercept - Extra()) / fit.slope);
      Draw();
   }
   void Jump()
   {
      if (fit.jumps.empty())
         return;
      const auto &j = fit.jumps[nextJump % fit.jumps.size()];
      for (size_t i = 0; i < points.size(); ++i)
         if (points[i].fixed == j.left) {
            center = points[i];
            const auto delta = (j.right - j.left) / 2;
            center.fixed += delta;
            center.moving += delta;
            hits->SetSelection(int(i));
            skip->Enable(true);
            zoom->SetSelection(6);
            Draw();
            nextJump = (nextJump + 1) % fit.jumps.size();
            break;
         }
   }
   void Pin()
   {
      if (!Valid() || !ReadCenters())
         return;
      const auto movingSource = MakeSource(B());
      if (center.fixed < Begin() || center.fixed >= End() ||
          center.moving < movingSource.begin || center.moving >= movingSource.end) {
         Message(XO("Pick a hit within the recorded range of both guides.").Translation());
         return;
      }
      if (scope->GetSelection() > 0 && center.moving < boundaries[scope->GetSelection()]) {
         Message(XO("Pin a hit in the restarted recording.").Translation());
         return;
      }
      // A manually picked pair specifies the complete alignment at that hit.
      // Do not add an earlier preview nudge a second time.
      extra->ChangeValue("0");
      lastShift = 0;
      const auto limit = clock->GetValue() ? 2 : 1;
      const auto pins =
         std::count_if(points.begin(), points.end(), [](const auto &p) { return p.manual; });
      auto it = points.end();
      for (auto p = points.begin(); p != points.end(); ++p) {
         if (!p->manual)
            continue;
         if (it == points.end() ||
             std::abs(p->fixed - center.fixed) < std::abs(it->fixed - center.fixed))
            it = p;
      }
      if (it != points.end() && (pins >= limit || std::abs(it->fixed - center.fixed) < rate))
         points.erase(it);
      points.erase(std::remove_if(points.begin(), points.end(),
                                  [&](auto p) {
                                     return !p.manual &&
                                            std::abs(p.fixed - center.fixed) < rate;
                                  }),
                   points.end());
      if (points.size() >= 160) {
         Message(XO("Clear some hits before adding more.").Translation());
         return;
      }
      points.push_back({center.fixed, center.moving, true});
      Refit();
      Draw();
   }
   void Analyze()
   {
      if (!Valid())
         return;
      std::optional<Point> seed;
      for (auto p : points)
         if (p.manual) {
            seed = p;
            break;
         }
      std::vector<Point> found;
      try {
         wxProgressDialog progress(
            XO("Sync Recorders").Translation(), XO("Finding common hits...").Translation(), 100,
            this, wxPD_CAN_ABORT | wxPD_ELAPSED_TIME | wxPD_AUTO_HIDE | wxPD_APP_MODAL);
         Scan scan{rate, MakeSource(A()), MakeSource(B()), [&](int pct) {
                      return progress.Update(
                         pct, pct < 25 ? XO("Finding the starting offset...").Translation()
                              : pct < 90
                                 ? XO("Checking timing across the recording...").Translation()
                                 : XO("Checking for timing jumps...").Translation());
                   }};
         found = scan.run(search->GetValue(), 49, seed);
      } catch (const Cancelled &) {
         return;
      }
      if (found.size() <= size_t(seed.has_value())) {
         Message(XO("No clear matches. Try another channel, widen the search or pin one common "
                    "hit first.")
                    .Translation());
         return;
      }
      for (auto p : points)
         if (p.manual && seed && p.fixed != seed->fixed)
            found.push_back(p);
      points = std::move(found);
      Refit();
      if (!fit.jumps.empty())
         Jump();
      else {
         auto it = std::find_if(points.begin(), points.end(), [&](const Point &p) {
            return std::abs(fit.residual(p)) <= rate * .0015;
         });
         Visit(it == points.end() ? 0 : int(it - points.begin()));
      }
   }

   void Apply();

 public:
   SyncDialog(AudacityProject &p, std::vector<WaveTrack *> available);
};

SyncDialog::SyncDialog(AudacityProject &p, std::vector<WaveTrack *> available)
    : wxDialog(&ProjectWindow::Get(p), wxID_ANY, XO("Sync Recorders").Translation(),
               wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
      project(p), tracks(std::move(available))
{
   auto *root = new wxBoxSizer(wxVERTICAL);
   auto line = [&] {
      auto *s = new wxBoxSizer(wxHORIZONTAL);
      root->Add(s, 0, wxEXPAND | wxLEFT | wxTOP | wxRIGHT, margin);
      return s;
   };
   for (auto *t : tracks)
      for (size_t i = 0; i < t->NChannels(); ++i) {
         const auto suffix = t->NChannels() == 1 ? "" : (i == 0 ? "  [L]" : "  [R]");
         guides.push_back({t, i, t->GetName() + suffix});
      }
   auto *s = line();
   for (int i = 0; i < 2; ++i) {
      Label(s, i ? XO("Moving").Translation() : XO("Fixed").Translation());
      auto *c = choose[i] = new wxChoice(this, wxID_ANY);
      for (auto &g : guides)
         c->Append(g.label);
      c->SetMinSize(FromDIP(wxSize(140, -1)));
      c->SetSelection(i ? int(tracks[0]->NChannels()) : 0);
      s->Add(c, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, margin);
      c->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { ResetGuides(); });
   }
   scope = new wxChoice(this, wxID_ANY);
   scope->SetMinSize(FromDIP(wxSize(213, -1)));
   s->Add(scope, 0, wxALIGN_CENTER_VERTICAL);
   scope->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
      if (scope->GetSelection() > 0) {
         clock->SetValue(false);
         center.moving = boundaries[scope->GetSelection()];
         center.fixed = center.moving;
         zoom->SetSelection(5);
      }
      clock->Enable(scope->GetSelection() == 0);
      extra->ChangeValue("0");
      lastShift = 0;
      points.clear();
      Refit();
      Draw();
   });

   s = line();
   Label(s, XO("Search +/- seconds").Translation());
   search = new wxSpinCtrl(this, wxID_ANY, "90", wxDefaultPosition, FromDIP(wxSize(88, -1)),
                           wxSP_ARROW_KEYS, 1, 900, 90);
   s->Add(search, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, margin);
   analyze = Button(s, XO("Analyze").Translation(), [this] { Analyze(); });
   clock = new wxCheckBox(this, wxID_ANY, XO("Correct clock drift").Translation());
   clock->SetValue(true);
   s->Add(clock, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, margin);
   clock->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) {
      if (!clock->GetValue()) {
         bool first = true;
         for (auto &p : points)
            if (p.manual) {
               p.manual = first;
               first = false;
            }
      }
      Refit();
      Draw();
   });
   s->AddStretchSpacer();
   jump = Button(s, XO("View jump").Translation(), [this] { Jump(); });
   Label(s, XO("View").Translation());
   zoom = new wxChoice(this, wxID_ANY);
   for (auto t : {"64 samples", "256 samples", "1024 samples", "4096 samples", "16384 samples",
                  "2 seconds", "10 seconds"})
      zoom->Append(t);
   zoom->SetSelection(4);
   zoom->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) { Draw(); });
   s->Add(zoom, 0, wxALIGN_CENTER_VERTICAL);

   auto *middle = new wxBoxSizer(wxHORIZONTAL);
   root->Add(middle, 1, wxEXPAND | wxALL, margin);
   auto *rail = new wxBoxSizer(wxVERTICAL);
   middle->Add(rail, 0, wxEXPAND | wxRIGHT, margin);
   rail->Add(new wxStaticText(this, wxID_ANY, XO("Also move with guide").Translation()), 0,
             wxBOTTOM, margin);
   linked = new wxCheckListBox(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(220, 102)), 0,
                               nullptr, wxLB_HSCROLL);
   rail->Add(linked, 1, wxEXPAND);
   rail->Add(new wxStaticText(this, wxID_ANY, XO("Hits / error in samples").Translation()), 0,
             wxTOP | wxBOTTOM, margin);
   hits = new wxListBox(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(220, 110)), 0,
                        nullptr, wxLB_HSCROLL);
   rail->Add(hits, 2, wxEXPAND);
   hits->Bind(wxEVT_LISTBOX, [this](wxCommandEvent &e) { Visit(e.GetSelection()); });
   s = new wxBoxSizer(wxHORIZONTAL);
   rail->Add(s, 0, wxEXPAND | wxTOP, margin);
   skip = Button(s, XO("Skip / use").Translation(), [this] {
      const int i = hits->GetSelection();
      if (i < 0)
         return;
      auto &p = points[i];
      p.excluded = !p.excluded;
      p.manual = false;
      Refit();
      Visit(i);
   });
   Button(s, XO("Clear hits").Translation(), [this] {
      points.clear();
      Refit();
      Draw();
   });
   review = new WaveReview(this);
   middle->Add(review, 1, wxEXPAND);
   review->zoom = [this](int n) { Zoom(n); };
   review->move = [this](bool lower, bool both, Frame delta) {
      if (both || lower)
         center.moving += delta;
      if (both || !lower)
         center.fixed += delta;
      Draw();
   };

   s = line();
   Label(s, XO("Position").Translation());
   timeline = new wxSlider(this, wxID_ANY, 0, 0, 10000);
   s->Add(timeline, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, margin);
   timeline->Bind(wxEVT_SLIDER, [this](wxCommandEvent &) {
      const auto pos =
         Begin() + std::llround((End() - Begin()) * (timeline->GetValue() / 10000.));
      center.moving = fit.support ? std::llround((pos - fit.intercept - Extra()) / fit.slope)
                                  : center.moving + pos - center.fixed;
      center.fixed = pos;
      Draw();
   });
   Label(s, XO("Moving center").Translation());
   for (int d : {-1000, -1, 1, 1000})
      Button(s, wxString::Format("%+d", d), [this, d] {
         if (ReadCenters()) {
            center.moving += d;
            Draw();
         }
      });
   s = line();
   Label(s, XO("Click a peak to center it. Drag either guide, Shift-drag both, scroll to zoom. "
               "* marks the analysis channel.")
               .Translation());
   s = line();
   Label(s, XO("Fixed sample").Translation());
   fixed = Field(s, 140);
   Label(s, XO("Moving sample").Translation());
   moving = Field(s, 140);
   for (auto *field : {fixed, moving})
      field->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) {
         if (ReadCenters())
            Draw();
      });
   Button(s, XO("Go").Translation(), [this] {
      if (ReadCenters())
         Draw();
   });
   Button(s, XO("Pin pair").Translation(), [this] { Pin(); })
      ->SetToolTip(
         XO("One pair fixes the shift. Two set the rate. A third replaces the nearer pin.")
            .Translation());
   Button(s, XO("Match here").Translation(),
          [this] {
             if (!Valid() || !ReadCenters())
                return;
             Scan scan{rate, MakeSource(A()), MakeSource(B()), {}};
             const auto point = scan.match(center.fixed, center.lag(), 2);
             if (!point) {
                Message(XO("No distinct match near the cursor.").Translation());
                return;
             }
             center = *point;
             Draw();
          })
      ->SetToolTip(
         XO("Find a nearby transient on both guides. Use Pin pair to keep it.").Translation());

   s = line();
   Label(s, XO("Extra shift (samples)").Translation());
   extra = Field(s, 116);
   extra->Bind(wxEVT_TEXT, [this](wxCommandEvent &) {
      const auto offset = Extra();
      center.moving += std::llround((lastShift - offset) / fit.slope);
      lastShift = offset;
      Draw();
   });
   extra->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent &) { Draw(); });
   for (int d : {-1, 1})
      Button(s, wxString::Format("%+d", d),
             [this, d] { extra->SetValue(Number(Extra() + d)); });
   details = Label(s, {}, 1);
   status = Label(line(), {}, 1);
   warning = Label(line(), {}, 1);
   for (auto *l : {status, warning, details})
      l->SetMinSize(wxSize(1, l->GetCharHeight() + 5));
   s = line();
   s->AddStretchSpacer();
   auto *cancel = new wxButton(this, wxID_CANCEL);
   s->Add(cancel, 0, wxRIGHT, margin);
   apply = Button(s, XO("Apply sync").Translation(), [this] { Apply(); });
   root->AddSpacer(margin);
   SetSizer(root);
   ResetGuides();
   SetMinSize(GetBestSize());
   SetSize(FromDIP(wxSize(1020, 696)));
   CentreOnParent();
}

void SyncDialog::Apply()
{
   if (!Valid() || !apply->IsEnabled())
      return;
   const bool restart = scope->GetSelection() > 0;
   const auto shift = Extra();
   const auto from = restart ? boundaries[scope->GetSelection()] : 0;
   const auto ratio = fit.slope;
   if (ratio == 1. && std::llround(fit.intercept) + shift == 0) {
      Message(XO("No timing change to apply.").Translation());
      return;
   }
   std::vector<WaveTrack *> group{B().track};
   for (size_t i = 0; i < followers.size(); ++i)
      if (linked->IsChecked(i))
         group.push_back(followers[i]);

   // Preflight all channels before touching any clip. Preserve fractional
   // origin across file rollovers and scale any existing gaps with the clock.
   std::vector<std::pair<WaveClip *, double>> changes;
   wxString list;
   for (auto *t : group) {
      list += "\n  " + t->GetName();
      if (t->GetRate() != rate) {
         Message(XO("All moving tracks must have the same sample rate.").Translation());
         return;
      }
      if (t->NChannels() == 2) {
         const auto &left = t->GetClips();
         const auto &right = t->GetChannel(1)->GetTrack().GetClips();
         if (left.size() != right.size() ||
             !std::equal(left.begin(), left.end(), right.begin(),
                         [](const auto &a, const auto &b) {
                            return a->GetPlayStartTime() == b->GetPlayStartTime() &&
                                   a->GetPlayEndTime() == b->GetPlayEndTime() &&
                                   a->GetVisibleSampleCount() == b->GetVisibleSampleCount() &&
                                   a->GetStretchRatio() == b->GetStretchRatio();
                         })) {
            Message(XO("The stereo clip boundaries do not match. Align both sides first.")
                       .Translation());
            return;
         }
      }
      for (const auto channel : t->Channels()) {
         std::vector<std::pair<Frame, Frame>> spans;
         bool any = false;
         for (const auto &clip : channel->GetTrack().GetClips()) {
            const Frame a = std::llround(clip->GetPlayStartTime() * rate);
            const Frame b = std::llround(clip->GetPlayEndTime() * rate);
            if (restart && a < from) {
               if (b > from) {
                  Message(XO("A clip crosses the restart. Split it first or remove that track "
                             "from the group.")
                             .Translation());
                  return;
               }
               spans.emplace_back(a, b);
               continue;
            }
            const double combined = ratio * clip->GetStretchRatio();
            if (ratio != 1. &&
                ((!clip->UsesRecorderClock() && clip->GetStretchRatio() != 1.) ||
                 combined < .998 || combined > 1.002 || !clip->GetCutLines().empty())) {
               Message(XO("Clock correction needs unstretched clips without cut lines, within "
                          "2000 ppm.")
                          .Translation());
               return;
            }
            const double origin = (clip->GetSequenceStartTime() + clip->GetTrimLeft()) * rate;
            const double target = fit.map(origin) + shift;
            const auto end =
               target +
               ratio * ((clip->GetSequenceEndTime() - clip->GetTrimRight()) * rate - origin);
            spans.emplace_back(std::llround(target), std::llround(end));
            changes.emplace_back(clip.get(), target / rate);
            any = true;
         }
         std::sort(spans.begin(), spans.end());
         for (size_t i = 0; i < spans.size(); ++i) {
            if (spans[i].second <= spans[i].first ||
                (i && spans[i].first < spans[i - 1].second)) {
               Message(XO("This correction would overlap or collapse clips. No changes made.")
                          .Translation());
               return;
            }
         }
         if (!any) {
            Message(XO("No matching clips on one of the moving tracks.").Translation());
            return;
         }
      }
   }
   auto confirm = status->GetLabel();
   if (restart)
      confirm +=
         XO("\nOnly clips starting at or after sample %s.").Format(Number(from)).Translation();
   if (wxMessageBox(confirm + "\n\n" + XO("Move these tracks together?").Translation() + list,
                    XO("Sync Recorders").Translation(),
                    wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, this) != wxYES)
      return;
   wxString entry =
      wxString::Format("Fixed %s, moving %s, %d Hz, duration x%.15f, shift %+.6f samples",
                       A().label, B().label, rate, ratio, fit.intercept + shift);
   if (restart)
      entry += " from sample " + Number(from);
   entry += "\nTracks" + list + "\n";
   for (auto p : points)
      if (!p.excluded)
         entry +=
            (p.manual ? "  pin " : "  hit ") + Number(p.fixed) + "  " + Number(p.moving) + "\n";
   for (auto &c : changes)
      c.first->CorrectRecorderClock(ratio, c.second);
   RecordStemClockChange(project, entry);
   ProjectHistory::Get(project).PushState(XO("Synchronized recorder tracks"),
                                          XO("Sync Recorders"));
   TrackPanel::Get(project).Refresh(false);
   EndModal(wxID_OK);
}
} // namespace

void ShowRecorderSync(AudacityProject &project)
{
   auto *toolbar = OperationsToolBar::Get(project);
   if (toolbar && toolbar->IsRunning()) {
      wxMessageBox(XO("Wait for queued audio processing to finish.").Translation(),
                   XO("Sync Recorders").Translation(), wxOK, &ProjectWindow::Get(project));
      return;
   }
   std::vector<WaveTrack *> tracks;
   for (auto *track : TrackList::Get(project).Any<WaveTrack>())
      if (track->GetEndTime() > track->GetStartTime() && track->NChannels() <= 2)
         tracks.push_back(track);
   if (tracks.size() < 2) {
      wxMessageBox(XO("Sync needs two nonempty audio tracks.").Translation(),
                   XO("Sync Recorders").Translation(), wxOK, &ProjectWindow::Get(project));
      return;
   }
   SyncDialog dialog(project, std::move(tracks));
   dialog.ShowModal();
}

/*!********************************************************************

   Audacity: A Digital Audio Editor

   @file MovableControl.cpp

   @author Vitaly Sverchinsky

**********************************************************************/

#include "MovableControl.h"
#include <wx/sizer.h>

wxDEFINE_EVENT(EVT_MOVABLE_CONTROL_DRAG_STARTED, MovableControlEvent);
wxDEFINE_EVENT(EVT_MOVABLE_CONTROL_DRAG_POSITION, MovableControlEvent);
wxDEFINE_EVENT(EVT_MOVABLE_CONTROL_DRAG_FINISHED, MovableControlEvent);

MovableControlEvent::MovableControlEvent(wxEventType eventType, int winid)
   : wxCommandEvent(eventType, winid)
{
}

void MovableControlEvent::SetSourceIndex(int index) noexcept
{
   mSourceIndex = index;
}

int MovableControlEvent::GetSourceIndex() const noexcept
{
   return mSourceIndex;
}

void MovableControlEvent::SetTargetIndex(int index) noexcept
{
   mTargetIndex = index;
}
int MovableControlEvent::GetTargetIndex() const noexcept
{
   return mTargetIndex;
}

wxEvent* MovableControlEvent::Clone() const
{
   return new MovableControlEvent(*this);
}

MovableControl::MovableControl(wxWindow* parent,
             wxWindowID id,
             const wxPoint& pos,
             const wxSize& size,
             long style,
             const wxString& name)
{
   Create(parent, id, pos, size, style, name);
}

void MovableControl::Create(wxWindow* parent,
             wxWindowID id,
             const wxPoint& pos,
             const wxSize& size,
             long style,
             const wxString& name)
{
   wxWindow::Create(parent, id, pos, size, style, name);
   Bind(wxEVT_LEFT_DOWN, &MovableControl::OnMouseDown, this);
   Bind(wxEVT_LEFT_UP, &MovableControl::OnMouseUp, this);
   Bind(wxEVT_MOTION, &MovableControl::OnMove, this);
   Bind(wxEVT_KEY_DOWN, &MovableControl::OnKeyDown, this);
   Bind(wxEVT_MOUSE_CAPTURE_LOST, &MovableControl::OnMouseCaptureLost, this);
}

void MovableControl::ProcessDragEvent(wxWindow* target, wxEventType eventType)
{
   MovableControlEvent event(eventType);
   event.SetSourceIndex(mSourceIndex);
   event.SetTargetIndex(mTargetIndex);
   event.SetEventObject(this);
   target->GetEventHandler()->ProcessEvent(event);
}

int MovableControl::FindIndexInParent() const
{
   auto parent = GetParent();
   if(!parent)
      return -1;

   if(auto sizer = parent->GetSizer())
   {
      for(size_t i = 0, count = sizer->GetItemCount(); i < count; ++i)
      {
         if(sizer->GetItem(i)->GetWindow() == this)
            return static_cast<int>(i);
      }
   }
   return -1;
}

void MovableControl::OnKeyDown(wxKeyEvent& evt)
{
   const auto keyCode = evt.GetKeyCode();
   if(mMovable && evt.AltDown() && (keyCode == WXK_DOWN || keyCode == WXK_UP))
   {
#ifdef __WXOSX__
      {//don't allow auto-repeats
         static long lastEventTimestamp = 0;
         if(lastEventTimestamp == evt.GetTimestamp())
            return;//don't skip
         lastEventTimestamp = evt.GetTimestamp();
      }
#endif
      const auto sourceIndex = FindIndexInParent();
      if(sourceIndex == -1)
      {
         evt.Skip();
         return;
      }
      
      const int direction = keyCode == WXK_DOWN ? 1 : -1;
      const auto count = static_cast<int>(GetParent()->GetSizer()->GetItemCount());
      auto targetIndex = sourceIndex + direction;
      while (targetIndex >= 0 && targetIndex < count && !IsMovableItem(targetIndex))
         targetIndex += direction;
      if (targetIndex < 0 || targetIndex >= count)
         return;
      if(sourceIndex != targetIndex)
      {
         mSourceIndex = sourceIndex;
         mTargetIndex = targetIndex;
         ProcessDragEvent(GetParent(), EVT_MOVABLE_CONTROL_DRAG_FINISHED);
      }
   }
   else
      evt.Skip();
}

void MovableControl::SetDragHandle(wxWindow &handle)
{
   // Mouse events from a child window do not propagate to the row.
   handle.Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &event) { OnMouseDown(event); });
   handle.Bind(wxEVT_LEFT_DCLICK, [this](wxMouseEvent &event) { OnMouseDown(event); });
}

bool MovableControl::IsMovableItem(int index) const
{
   const auto *row = dynamic_cast<MovableControl *>(
      GetParent()->GetSizer()->GetItem(index)->GetWindow());
   return row && row->mMovable;
}

void MovableControl::OnMouseCaptureLost(wxMouseCaptureLostEvent &)
{
   if (mDragging)
      DragFinished(true);
}

void MovableControl::DragFinished(bool cancelled)
{
   mDragging = false;
   if (cancelled)
      mTargetIndex = mSourceIndex;
   if (auto *parent = GetParent())
      ProcessDragEvent(parent, EVT_MOVABLE_CONTROL_DRAG_FINISHED);
}

void MovableControl::OnMouseDown(wxMouseEvent &event)
{
   if (!mMovable || GetCapture()) {
      event.Skip();
      return;
   }

   mSourceIndex = mTargetIndex = FindIndexInParent();
   if (mSourceIndex < 0)
      return;

   CaptureMouse();
   mDragging = true;
   ProcessDragEvent(GetParent(), EVT_MOVABLE_CONTROL_DRAG_STARTED);
}

void MovableControl::OnMouseUp(wxMouseEvent &)
{
   if (!mDragging)
      return;

   mDragging = false;
   if (HasCapture())
      ReleaseMouse();
   DragFinished(false);
}

void MovableControl::OnMove(wxMouseEvent &event)
{
   if (!mDragging)
      return;

   auto *parent = GetParent();
   auto *sizer = parent ? dynamic_cast<wxBoxSizer *>(parent->GetSizer()) : nullptr;
   if (!sizer || sizer->GetOrientation() != wxVERTICAL ||
       mSourceIndex >= static_cast<int>(sizer->GetItemCount()))
      return;

   const auto y = parent->ScreenToClient(ClientToScreen(event.GetPosition())).y;
   const auto midpoint = [sizer](int index) {
      const auto *item = sizer->GetItem(index);
      return item->GetPosition().y + item->GetSize().y / 2;
   };
   auto target = mSourceIndex;
   const int direction = y < midpoint(mSourceIndex) ? -1 : 1;
   const auto count = static_cast<int>(sizer->GetItemCount());
   for (auto index = mSourceIndex + direction; index >= 0 && index < count;
        index += direction) {
      if ((direction < 0 && y > midpoint(index)) ||
          (direction > 0 && y < midpoint(index)))
         break;
      if (IsMovableItem(index))
         target = index;
   }
   if (target != mTargetIndex) {
      mTargetIndex = target;
      ProcessDragEvent(parent, EVT_MOVABLE_CONTROL_DRAG_POSITION);
   }
}

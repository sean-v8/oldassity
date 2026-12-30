#ifndef __OLDASSITY_EXPORT_STEMS__
#define __OLDASSITY_EXPORT_STEMS__

class AudacityProject;
class wxString;
void RecordStemClockChange(AudacityProject &project, const wxString &entry);

class wxWindow;
class wxTextCtrl;
bool IsStemSyncNotesWindow(const wxWindow &window);
wxTextCtrl *GetFocusedStemSyncNotesEditor();
void FinishStemSyncNotesEdit(AudacityProject &project);
wxWindow *CreateStemSyncNotesPanel(AudacityProject &project, wxWindow *parent);
void EditStemSyncNotes(AudacityProject &project);
void ExportStems(AudacityProject &project);

#endif

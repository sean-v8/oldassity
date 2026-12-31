/**********************************************************************

  Audacity: A Digital Audio Editor

  ExportProgressUI.cpp

  Vitaly Sverchinsky

**********************************************************************/

#include "ExportProgressUI.h"

#include "Export.h"
#include "ExportPlugin.h"
#include "Internat.h"
#include "BasicUI.h"
#include "OldassityMessageBox.h"
#include "FileException.h"
#include "../toolbars/OperationsToolBar.h"
#include <mutex>

namespace
{
   class DialogExportProgressDelegate : public ExportProcessorDelegate
   {
      std::atomic<bool> mCancelled {false};
      std::atomic<bool> mStopped {false};
      std::atomic<double> mProgress {};
      
      AudacityProject *mProject;
      std::mutex mStatusMutex;
      TranslatableString mStatus;

      std::unique_ptr<BasicUI::ProgressDialog> mProgressDialog;
   public:
      explicit DialogExportProgressDelegate(AudacityProject *project) : mProject{project} {}

      bool IsCancelled() const override
      {
         return mCancelled;
      }

      bool IsStopped() const override
      {
         return mStopped;
      }
      
      void SetStatusString(const TranslatableString& str) override
      {
         const std::lock_guard lock{mStatusMutex};
         mStatus = str;
      }

      void OnProgress(double progress) override
      {
         mProgress = progress;
      }
      
      void CloseProgress() { mProgressDialog.reset(); }

      void UpdateUI()
      {
         constexpr long long ProgressSteps = 1000ul;
         
         TranslatableString status;
         {
            const std::lock_guard lock{mStatusMutex};
            status = mStatus;
         }
         if (!mProgressDialog)
            mProgressDialog = ExportProgressUI::MakeProgress(mProject, XO("Export"), status,
               BasicUI::ProgressShowStop | BasicUI::ProgressShowCancel);
         else
            mProgressDialog->SetMessage(status);

         const auto result = mProgressDialog->Poll(mProgress * ProgressSteps, ProgressSteps);

         if(result == BasicUI::ProgressResult::Cancelled)
         {
            if(!mStopped)
               mCancelled = true;
         }
         else if(result == BasicUI::ProgressResult::Stopped)
         {
            if(!mCancelled)
               mStopped = true;
         }
      }

      
   };

}

std::unique_ptr<BasicUI::ProgressDialog> ExportProgressUI::MakeProgress(
   AudacityProject *project, const TranslatableString &title,
   const TranslatableString &message, unsigned flags)
{
   if (project)
      if (auto *toolbar = OperationsToolBar::Get(*project))
         if (auto progress = toolbar->StartEffectProgress(title, message, flags, false, false, true))
            return progress;
   return BasicUI::MakeProgress(title, message, flags);
}

ExportResult ExportProgressUI::Show(ExportTask exportTask, AudacityProject *project)
{
   assert(exportTask.valid());

   auto f = exportTask.get_future();
   DialogExportProgressDelegate delegate{project};
   std::thread(std::move(exportTask), std::ref(delegate)).detach();
   auto result = ExportResult::Error;
   while(f.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
      delegate.UpdateUI();

   delegate.CloseProgress();
   ExceptionWrappedCall([&] { result = f.get(); });

   if(result == ExportResult::Error)
   {
      BasicUI::ShowErrorDialog(
         {}, XO("Export error"),
         XO("Export completed with error."), {},
         BasicUI::ErrorDialogOptions { BasicUI::ErrorDialogType::ModalError });
   }

   return result;
}

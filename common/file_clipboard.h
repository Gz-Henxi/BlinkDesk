// 把对方复制的文件放进本机剪贴板。
// 用的是资源管理器认识的「虚拟文件」：CFSTR_FILEDESCRIPTORW（文件名、大小、时间）+ CFSTR_FILECONTENTS（每个文件一个 IStream）。
// 在资源管理器里粘贴时，它读 IStream，我们才向对方要这一段数据（FileService::Reader），资源管理器自己显示复制进度、可以取消。
// 自己一个 STA 线程：OLE 剪贴板要求；IStream::Read 会阻塞等网络，放在单独线程里不卡别的。
#pragma once
#include <windows.h>
#include <ole2.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "common/file_transfer.h"

namespace rc {

class RemoteFilesClipboard {
 public:
  explicit RemoteFilesClipboard(FileService* svc);
  ~RemoteFilesClipboard();
  RemoteFilesClipboard(const RemoteFilesClipboard&) = delete;
  RemoteFilesClipboard& operator=(const RemoteFilesClipboard&) = delete;

  void Put(std::shared_ptr<const FileList> l);  // 任意线程
  void Clear();                                 // 断开时：剪贴板里还是我们放的远程文件就清掉（粘贴不了了）
  // 对方拖出来的文件，在本机接着拖（DoDragDrop）。ui_thread = 远程窗口的线程（鼠标在它那里按着，
  // 要和它共用输入状态才能接过鼠标）。本机左键已经松开了就改放进剪贴板。done 在本类的线程里调：
  // dragged = 真的拖了（false = 放进了剪贴板），effect = 落下的结果（DROPEFFECT_NONE = 没落在能放的地方）
  void StartDrag(std::shared_ptr<const FileList> l, DWORD ui_thread, std::function<void(bool dragged, DWORD effect)> done);

  // 剪贴板里是不是我们放的远程文件（ClipboardSync 据此不把它当成「用户复制了文件」再发回去）
  static bool IsOurs();

 private:
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp);
  void ThreadMain();

  FileService* svc_;
  std::thread thread_;
  std::atomic<HWND> hwnd_{nullptr};
  std::mutex mu_;
  std::shared_ptr<const FileList> pending_;
  std::shared_ptr<const FileList> drag_pending_;
  DWORD drag_ui_thread_ = 0;
  std::function<void(bool, DWORD)> drag_done_;
  IDataObject* current_ = nullptr;  // 只在线程里用
};

}  // namespace rc

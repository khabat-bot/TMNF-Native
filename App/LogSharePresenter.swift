import UIKit

enum LogSharePresenter {
    static func present(fileURL: URL) {
        DispatchQueue.main.async {
            let scenes = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }
            let windows = scenes.flatMap { $0.windows }
            guard let window = windows.first(where: { $0.isKeyWindow }) ?? windows.first,
                  let root = window.rootViewController else {
                return
            }
            var top = root
            while let presented = top.presentedViewController {
                top = presented
            }
            if top is UIActivityViewController { return }

            let controller = UIActivityViewController(activityItems: [fileURL], applicationActivities: nil)
            if let popover = controller.popoverPresentationController {
                popover.sourceView = top.view
                popover.sourceRect = CGRect(
                    x: top.view.bounds.midX,
                    y: top.view.bounds.midY,
                    width: 0,
                    height: 0
                )
            }
            top.present(controller, animated: true)
        }
    }
}

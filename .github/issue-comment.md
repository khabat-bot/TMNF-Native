Export log is fixed on `main` in its own commit `f1f88d3` (Step 5 is `35e3a4e`). **Build unsigned IPA** passed (job 157998962887). Version is now **0.5.1 (6)**.

**What changed**
- Replaced the SwiftUI `.sheet` share sheet with a UIKit `UIActivityViewController` presented from the window's top-most view controller on the main thread. There is no blank presented controller.
- If the log file cannot be written or its URL is nil, **Export log** does not open the share sheet; it appends `[export] FAILED: could not write log file` to the log.
- Added **Copy log**: it puts the whole log text on `UIPasteboard.general.string` and appends `[export] Log copied to clipboard.` to the log as the confirmation.
- The Log panel stays usable after the share sheet is dismissed.

**How to get the log out now**
- **Export log** opens the iOS share sheet with `TMNF-Native-log.txt`. If writing fails, the log says so and no sheet opens.
- **Copy log** copies the whole log; paste it straight into chat.

Please install **0.5.1 (6)** and confirm both **Export log** and **Copy log** work.

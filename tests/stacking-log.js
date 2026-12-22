// KWin script for debugging: logs the stacking order of normal windows on
// every change, plus activation changes, to the journal (top window last).
//
//   id=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript "$PWD/tests/stacking-log.js" kup-stacking)
//   qdbus6 org.kde.KWin /Scripting/Script$id org.kde.kwin.Script.run
//   journalctl --user -f | grep kup-stacking
//   qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript kup-stacking

function describe(w) {
    return (w.caption || w.resourceClass).substring(0, 30) + (w.minimized ? " (min)" : "");
}

let last = "";
function logStacking(reason) {
    const order = workspace.stackingOrder.filter(w => w.normalWindow && !w.deleted).map(describe).join(" < ");
    if (order === last && reason === "stacking") {
        return;
    }
    last = order;
    const active = workspace.activeWindow ? describe(workspace.activeWindow) : "none";
    console.log("kup-stacking " + reason + ": active=" + active + " | " + order);
}

function watch(w) {
    w.stackingOrderChanged.connect(() => logStacking("stacking"));
    w.minimizedChanged.connect(() => logStacking("minimized"));
}
workspace.windowList().forEach(watch);
workspace.windowAdded.connect(w => { watch(w); logStacking("added"); });
workspace.windowActivated.connect(() => logStacking("activated"));
logStacking("start");

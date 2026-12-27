// Copyright 2026 Jabern
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// What a page gets from .NET methods that return a Task, with Microsoft's .NET library. Not part of the
// suite, which has no .NET: compile it with csc against the Microsoft.Web.WebView2.Core.dll of an SDK and Windows
// Forms, and run it in a prefix with .NET Framework 4.8 or the .NET desktop runtime. WV2_TEST_DATA is the
// user data folder, WV2_TEST_TARGET a TargetCompatibleBrowserVersion.
// - SDK 1.0.4402.50: each method gives its result or its error; Never waits until .NET collects its garbage.
// - older ones: all of them but Plain give null.
// - older ones with WINE_WEBVIEW2_AWAIT_TASKS=1: results as with the new one, but RunVoid throws an exception on
//   the thread of the window, and the program ends at LateBad.
using System; using System.Drawing; using System.Threading; using System.Threading.Tasks; using System.Runtime.InteropServices; using System.Windows.Forms; using Microsoft.Web.WebView2.Core;
[ComVisible(true), ClassInterface(ClassInterfaceType.AutoDual)]
public class HostObject {
  public async Task<string> Late(string a) { await Task.Delay(300); return "late " + a; }
  public async Task LateVoid() { await Task.Delay(300); }
  public async Task<string> LateBad() { await Task.Delay(100); throw new InvalidOperationException("my error"); }
  public Task<int> Done() { return Task.FromResult(5); }
  public Task DoneVoid() { return Task.CompletedTask; }
  public Task RunVoid() { return Task.Run(() => Thread.Sleep(200)); }
  public Task<int> PoolBad() { return Task.Run(new Func<int>(() => { throw new ArgumentException("pool error"); })); }
  public Task<string> Never() { return new TaskCompletionSource<string>().Task; }
  public string Plain() { return "plain"; }
}
public static class DotnetTasks {
  static void Say(string s) { Console.WriteLine(s); Console.Out.Flush(); }
  static async void Go(Form f) {
    try {
      var o = new CoreWebView2EnvironmentOptions(); var target = Environment.GetEnvironmentVariable("WV2_TEST_TARGET"); if (!string.IsNullOrEmpty(target)) o.TargetCompatibleBrowserVersion = target;
      var env = await CoreWebView2Environment.CreateAsync(null, Environment.GetEnvironmentVariable("WV2_TEST_DATA"), o);
      var c = await env.CreateCoreWebView2ControllerAsync(f.Handle); c.Bounds = new Rectangle(0, 0, 300, 200); var w = c.CoreWebView2;
      w.AddHostObjectToScript("h", new HostObject());
      var done = new TaskCompletionSource<bool>(); w.NavigationCompleted += (s, e) => done.TrySetResult(true);
      w.NavigateToString("<script>window.r={};function go(n,...a){r[n]='waiting';chrome.webview.hostObjects.h[n](...a).then(x=>r[n]='ok '+JSON.stringify(x),e=>r[n]='threw '+e.message)}</script>"); await done.Task;
      foreach (var n in new[] { "Plain", "Late", "Done", "Never", "DoneVoid", "LateVoid", "RunVoid", "LateBad", "PoolBad" }) {
        await w.ExecuteScriptAsync("go('" + n + "'" + (n == "Late" ? ",'a'" : "") + ")"); await Task.Delay(900);
        Say("  " + n.PadRight(9) + " " + await w.ExecuteScriptAsync("r['" + n + "']")); }
      c.Close(); await Task.Delay(300); Say("  closed"); } catch (Exception e) { Say("  FAILED " + e.GetType().Name + " " + e.Message); }
    Application.Exit(); }
  [STAThread] public static void Main() {
    Say("runtime " + Environment.Version + ", library " + typeof(CoreWebView2).Assembly.GetName().Version);
    Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
    Application.ThreadException += (s, e) => Say("  !! UI thread: " + e.Exception.GetType().Name);
    AppDomain.CurrentDomain.UnhandledException += (s, e) => Say("  !! ends the program: " + e.ExceptionObject.GetType().Name);
    var f = new Form(); f.Load += (s, e) => Go(f); Application.Run(f); } }

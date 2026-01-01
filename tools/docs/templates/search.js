// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
(function () {
  var doc = document.documentElement;
  var root = document.body.getAttribute("data-root") || "";

  // Theme toggle: system by default, manual choice is remembered.
  var tbtn = document.getElementById("theme-btn");
  function current() {
    var t = doc.getAttribute("data-theme");
    if (t) { return t; }
    return window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light";
  }
  if (tbtn) {
    tbtn.hidden = false;
    tbtn.addEventListener("click", function () {
      var next = current() === "dark" ? "light" : "dark";
      doc.setAttribute("data-theme", next);
      try { localStorage.setItem("ob-theme", next); } catch (e) { /* private mode */ }
    });
  }

  // Mobile menu.
  var mbtn = document.getElementById("menu-btn");
  if (mbtn) {
    mbtn.hidden = false;
    doc.classList.add("js-menu");
    mbtn.addEventListener("click", function () {
      var open = doc.classList.toggle("menu-open");
      mbtn.setAttribute("aria-expanded", open ? "true" : "false");
    });
    document.getElementById("sidebar").addEventListener("click", function (e) {
      if (e.target.closest && e.target.closest("a")) { doc.classList.remove("menu-open"); mbtn.setAttribute("aria-expanded", "false"); }
    });
  }

  // Search.
  var box = document.getElementById("search");
  var q = document.getElementById("q");
  var out = document.getElementById("results");
  var data = window.OB_SEARCH;
  if (!box || !q || !out || !data) { return; }
  box.hidden = false;
  function run() {
    var terms = q.value.toLowerCase().split(/\s+/).filter(Boolean);
    out.textContent = "";
    if (!terms.length) { return; }
    var shown = 0;
    data.forEach(function (d) {
      var hay = (d.t + " " + d.s + " " + d.b).toLowerCase();
      if (shown < 20 && terms.every(function (t) { return hay.indexOf(t) >= 0; })) {
        var li = document.createElement("li");
        var a = document.createElement("a");
        a.href = root + d.p;
        var t = document.createElement("span");
        t.className = "r-title";
        t.textContent = d.t;
        var s = document.createElement("span");
        s.className = "r-sum";
        s.textContent = d.s;
        a.appendChild(t);
        a.appendChild(s);
        li.appendChild(a);
        out.appendChild(li);
        shown++;
      }
    });
    if (!shown) {
      var none = document.createElement("li");
      none.className = "r-none";
      none.textContent = "No pages match.";
      out.appendChild(none);
    }
  }
  q.addEventListener("input", run);
  q.addEventListener("keydown", function (e) {
    if (e.key === "Escape") { q.value = ""; out.textContent = ""; q.blur(); }
    if (e.key === "ArrowDown") { var f = out.querySelector("a"); if (f) { f.focus(); e.preventDefault(); } }
  });
  out.addEventListener("keydown", function (e) {
    var a = document.activeElement;
    var li = a && a.parentNode;
    if (e.key === "ArrowDown" && li && li.nextElementSibling) { li.nextElementSibling.querySelector("a").focus(); e.preventDefault(); }
    if (e.key === "ArrowUp") { if (li && li.previousElementSibling) { li.previousElementSibling.querySelector("a").focus(); } else { q.focus(); } e.preventDefault(); }
    if (e.key === "Escape") { q.focus(); }
  });
  document.addEventListener("keydown", function (e) {
    var tag = (e.target.tagName || "").toLowerCase();
    if (e.key === "/" && tag !== "input" && tag !== "textarea") { e.preventDefault(); q.focus(); }
  });
  document.addEventListener("click", function (e) {
    if (!box.contains(e.target)) { out.textContent = ""; }
  });
})();

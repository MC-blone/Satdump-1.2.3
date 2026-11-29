(function () {
  // ---------- 主题切换 ----------
  var themeBtn = document.getElementById("theme-toggle");
  var root = document.documentElement;

  function applyTheme(theme) {
    if (theme === "dark") {
      root.setAttribute("data-theme", "dark");
      themeBtn.textContent = "☀️";
    } else {
      root.removeAttribute("data-theme");
      themeBtn.textContent = "🌙";
    }
    localStorage.setItem("sd-theme", theme);
  }

  var savedTheme =
    localStorage.getItem("sd-theme") ||
    (window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
  applyTheme(savedTheme);

  themeBtn.addEventListener("click", function () {
    var current = root.getAttribute("data-theme") === "dark" ? "dark" : "light";
    applyTheme(current === "dark" ? "light" : "dark");
  });

  // ---------- 语言切换（自动识别浏览器语言，手动选择优先） ----------
  var langBtn = document.getElementById("lang-toggle");
  var isZh = true;

  function applyLang(zh) {
    isZh = zh;
    document.querySelectorAll(".lang-zh").forEach(function (el) {
      el.hidden = !zh;
    });
    document.querySelectorAll(".lang-en").forEach(function (el) {
      el.hidden = zh;
    });
    document.documentElement.lang = zh ? "zh-CN" : "en";
    langBtn.textContent = zh ? "EN" : "中";
    localStorage.setItem("sd-lang", zh ? "zh" : "en");
  }

  var savedLang = localStorage.getItem("sd-lang");
  if (savedLang) {
    // 用户手动选过，优先记忆
    applyLang(savedLang !== "en");
  } else {
    // 首次访问，按浏览器语言判断
    var browserLang = (
      navigator.language ||
      navigator.userLanguage ||
      "en"
    ).toLowerCase();
    applyLang(browserLang.indexOf("zh") === 0);
  }

  langBtn.addEventListener("click", function () {
    applyLang(!isZh);
  });

  // ---------- 页面切换（侧边栏内切换，不刷新） ----------
  var navLinks = document.querySelectorAll(".nav-link");
  var pages = document.querySelectorAll(".page");

  function showPage(id) {
    pages.forEach(function (p) {
      p.classList.toggle("active", p.id === "page-" + id);
    });
    navLinks.forEach(function (l) {
      l.classList.toggle("active", l.dataset.page === id);
    });
    // 切页后滚到顶部
    window.scrollTo({
      top: 0,
      behavior: "instant" in window ? "instant" : "auto",
    });
    // 记住当前页，刷新后不丢
    sessionStorage.setItem("sd-page", id);
  }

  navLinks.forEach(function (link) {
    link.addEventListener("click", function (e) {
      e.preventDefault();
      showPage(link.dataset.page);
    });
  });

  // 默认打开 home，或恢复上次的页面
  var lastPage = sessionStorage.getItem("sd-page") || "home";
  if (document.getElementById("page-" + lastPage)) {
    showPage(lastPage);
  }
})();
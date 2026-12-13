const gamePicker = document.querySelector('.game-picker');
const builds = document.querySelectorAll('.download-builds .build');

function updateDownloadLinks() {
  const packageName = gamePicker.querySelector('input:checked').value;
  for (const build of builds) {
    build.href = build.href.replace(/\/(?:netblood|rednukem)-([^/]+)$/, `/${packageName}-$1`);
  }
}

gamePicker.addEventListener('change', updateDownloadLinks);
window.addEventListener('pageshow', updateDownloadLinks);
updateDownloadLinks();
gamePicker.hidden = false;

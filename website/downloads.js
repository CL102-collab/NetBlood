const gamePicker = document.querySelector('.game-picker');
const gameBuilds = document.querySelectorAll('.download-builds .build:not([data-shared-package])');

function updateDownloadLinks() {
  const packageName = gamePicker.querySelector('input:checked').value;
  for (const build of gameBuilds) {
    build.href = build.href.replace(/\/(?:netblood|rednukem)-([^/]+)$/, `/${packageName}-$1`);
  }
}

gamePicker.addEventListener('change', updateDownloadLinks);
window.addEventListener('pageshow', updateDownloadLinks);
updateDownloadLinks();
gamePicker.hidden = false;

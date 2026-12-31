/**
 * The runtime fingerprint decides which over-the-air updates fit an installed app.
 * Which Expo account ran the build does not change the app, so it is left out.
 */
module.exports = {
  sourceSkips: ['PackageJsonAndroidAndIosScriptsIfNotContainRun', 'ExpoConfigEASProject'],
};
